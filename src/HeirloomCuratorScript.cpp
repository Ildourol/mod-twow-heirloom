/*
 * Copyright (C) 2026+ Turtle WoW Module Contributors
 * mod-twow-heirloom
 */

#include "HeirloomCuratorScript.h"
#include "HeirloomCatalog.h"
#include "HeirloomConfig.h"
#include "HeirloomCuratorMail.h"
#include "HeirloomMgr.h"
#include "HeirloomPlayerScript.h"
#include "HeirloomWorldScript.h"
#include "Database/DatabaseEnv.h"
#include "Database/QueryResult.h"
#include "GossipDef.h"
#include "HonorMgr.h"
#include "ObjectMgr.h"
#include "Objects/Creature.h"
#include "Objects/Item.h"
#include "Objects/Player.h"
#include "Opcodes.h"
#include "ScriptObjects.h"
#include "Server/Packets/Item.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
    constexpr char MerchantPrefix[] = "TW_Merchant";
    constexpr char MerchantRequest[] = "TW_Merchant\t";
    constexpr size_t ItemsPerBatch = 8;
    constexpr size_t ItemsPerPage = 10;

    std::mutex ActiveCuratorMutex;
    std::unordered_map<ObjectGuid, ObjectGuid> ActiveCuratorByPlayer;

    void SendSingleItemQuery(uint32 entry, WorldSession* session)
    {
        if (!session)
            return;
        WorldPackets::Item::QueryItem query;
        query.itemEntry = entry;
        session->HandleItemQuerySingleOpcode(query);
    }

    bool IsWeaponShop(uint32 entry)
    {
        return entry == 2000221 || entry == 2000224;
    }

    bool IsCurator(uint32 entry)
    {
        return IsWeaponShop(entry) || entry == 2000201 || entry == 2000204;
    }

    bool IsFactionCurator(Player const* player, uint32 entry)
    {
        if (!player || !IsCurator(entry))
            return false;
        return player->GetTeam() == (entry == 2000204 || entry == 2000224 ? HORDE : ALLIANCE);
    }

    struct BracketUsage
    {
        uint32 spent = 0;
        std::vector<uint32> characterSlots;
        std::vector<uint32> sharedSlots;
    };

    struct Collection
    {
        bool perCharacter = false;
        std::vector<uint32> families;
        std::array<BracketUsage, HEIRLOOM_UNLOCK_BRACKETS.size()> brackets{};
    };

    std::mutex CollectionMutex;

    bool LoadCollection(Player* player, HeirloomPool pool, Collection& collection)
    {
        collection.perCharacter = sHeirloomConfig.UsesPerCharacterUnlocks();
        uint32 guid = player->GetObjectGuid().GetCounter();

        // The sentinel row distinguishes an empty collection from a failed read.
        std::unique_ptr<QueryResult> result = CharacterDatabase.PQuery(
            "SELECT 0, 0, 0, 0, 0, 0 UNION ALL "
            "SELECT family, milestone, earner_guid, unlock_slot, COALESCE(shared_slot, 0), unlock_cost "
            "FROM mod_heirloom_account_collection WHERE account_id = %u AND pool = %u",
            player->GetSession()->GetAccountId(), static_cast<uint32>(pool));
        if (!result)
            return false;

        do
        {
            Field* fields = result->Fetch();
            uint32 family = fields[0].GetUInt32();
            if (!family)
                continue;

            collection.families.push_back(family);
            uint32 milestone = fields[1].GetUInt32();
            auto bracket = std::find_if(HEIRLOOM_UNLOCK_BRACKETS.begin(), HEIRLOOM_UNLOCK_BRACKETS.end(),
                [milestone](HeirloomUnlockBracket const& candidate) { return candidate.id == milestone; });
            if (bracket == HEIRLOOM_UNLOCK_BRACKETS.end())
                continue;

            BracketUsage& usage = collection.brackets[bracket - HEIRLOOM_UNLOCK_BRACKETS.begin()];
            bool thisCharacter = fields[2].GetUInt32() == guid;
            if (!collection.perCharacter || thisCharacter)
                usage.spent += fields[5].GetUInt32();
            if (thisCharacter)
                usage.characterSlots.push_back(fields[3].GetUInt32());
            if (!collection.perCharacter && fields[4].GetUInt32())
                usage.sharedSlots.push_back(fields[4].GetUInt32());
        } while (result->NextRow());

        return true;
    }

    uint32 FindFreeSlot(std::vector<uint32> const& slots)
    {
        uint32 slot = 1;
        while (std::find(slots.begin(), slots.end(), slot) != slots.end())
            ++slot;
        return slot;
    }

    bool HasUnlocked(Collection const& collection, uint32 family)
    {
        return std::find(collection.families.begin(), collection.families.end(), family) != collection.families.end();
    }

    struct Allowance
    {
        uint32 milestone;
        uint64 remaining;
    };

    Allowance GetAllowance(Player const* player, Collection const& collection, HeirloomPool pool)
    {
        HeirloomUnlockLimits limits = sHeirloomConfig.GetUnlockLimits(pool);
        uint64 earned = 0;
        uint64 spent = 0;
        uint32 firstAvailable = 0;
        for (size_t i = 0; i < limits.size() && HEIRLOOM_UNLOCK_BRACKETS[i].level <= player->GetLevel(); ++i)
        {
            earned += limits[i];
            spent += collection.brackets[i].spent;
            if (!firstAvailable && collection.brackets[i].spent < limits[i])
                firstAvailable = static_cast<uint32>(i + 1);
        }

        return earned > spent ? Allowance{firstAvailable, earned - spent} : Allowance{0, 0};
    }

    uint32 UnlockCost(HeirloomPool pool, ItemPrototype const& offer)
    {
        return pool == HeirloomPool::Weapons && offer.InventoryType == INVTYPE_2HWEAPON ? 2u : 1u;
    }

    ItemPrototype const* GetOffer(Player* player, uint32 family)
    {
        return sObjectMgr.GetItemPrototype(family + HeirloomMgr::GetScaledLevel(player));
    }

    bool UsesVouchers()
    {
        return sHeirloomConfig.IsCollectionMailEnabled();
    }

    bool CanShop(Player* player)
    {
        if (!player || !player->GetSession())
            return false;
        bool isBot = HeirloomConfig::IsBotPlayer(player);
        if (!isBot && !player->GetSession()->GetAccountId())
            return false;
        if (!sHeirloomConfig.IsEnabled() || !sHeirloomConfig.IsCollectionEnabled() || !IsHeirloomCollectionReady())
            return false;
        return isBot || sWorld.getConfig(CONFIG_BOOL_ADDON_CHANNEL);
    }

    void OpenMerchant(Player* player, Creature* creature)
    {
        // Tortoise's existing client consumes this marker and hides the dialogue.
        player->PlayerTalkClass->ClearMenus();
        player->PlayerTalkClass->SendGossipMenu(HEIRLOOM_MERCHANT_TEXT, creature->GetObjectGuid());
    }

    void SendCurrency(Player* player, char const* command)
    {
        // The native panel reserves two footer fields for PvP currency. Item
        // costs use the native alternate-currency icons on each offer.
        nlohmann::json payload = {
            { "command", command },
            { "totalHonor", player->GetHonorMgr().GetSpendableHonor() },
            { "totalArena", player->GetHonorMgr().GetConquestPoints() }
        };
        player->SendAddonMessage(MerchantPrefix, payload.dump().c_str());
    }

    struct Offer
    {
        uint32 family;
        uint32 entry;
        uint32 price;
        uint32 priceCount;
        bool trained;
        bool canUse;
    };

    void PrimeOfferCache(Player* player, std::vector<Offer> const& offers)
    {
        // The client's first merchant page calls GetItemInfo synchronously.
        // Match the native merchant's cache pacing for the remaining pages.
        size_t firstPage = std::min(ItemsPerPage, offers.size());
        for (size_t i = 0; i < firstPage; ++i)
            SendSingleItemQuery(offers[i].entry, player->GetSession());

        uint32 delay = 100;
        for (size_t begin = firstPage; begin < offers.size(); begin += ItemsPerPage, delay += 50)
        {
            std::vector<uint32> entries;
            size_t end = std::min(begin + ItemsPerPage, offers.size());
            for (size_t i = begin; i < end; ++i)
                entries.push_back(offers[i].entry);
            player->m_Events.AddLambdaEventAtOffset([player, entries]()
            {
                if (!player->IsInWorld() || !player->GetSession())
                    return;
                for (uint32 entry : entries)
                    SendSingleItemQuery(entry, player->GetSession());
            }, delay);
        }
    }

    bool AppendStock(Player* player, HeirloomPool pool, std::vector<Offer>& offers)
    {
        Collection collection{};
        if (!LoadCollection(player, pool, collection))
            return false;

        Allowance allowance = GetAllowance(player, collection, pool);
        uint32 voucher = HeirloomVoucher(pool);
        bool requireVoucher = sHeirloomConfig.IsTokenRequirementEnabled(player);
        bool usesMail = UsesVouchers();
        uint32 held = (requireVoucher && usesMail) ? player->GetItemCount(voucher) : 0;
        if (requireVoucher && usesMail && player->GetSession() && !player->GetSession()->IsHeadless())
            SendSingleItemQuery(voucher, player->GetSession());

        HeirloomCatalog::VisitPoolFamilies(pool, [&](uint32 family)
        {
            ItemPrototype const* item = GetOffer(player, family);
            if (!item)
                return;
            bool unlocked = HasUnlocked(collection, family);
            bool trained = player->CanUseItem(item) == EQUIP_ERR_OK;
            uint32 units = UnlockCost(pool, *item);
            bool needsToken = requireVoucher && !unlocked;
            bool affordable = !needsToken || (allowance.remaining >= units && (!usesMail || held >= units));
            uint32 displayPrice = (needsToken && usesMail) ? voucher : 0;
            offers.push_back({family, item->ItemId, displayPrice, needsToken ? units : 0,
                trained, trained && affordable});
        });
        return true;
    }

    void SendStock(Player* player, bool weapons)
    {
        std::vector<Offer> offers;
        if (!AppendStock(player, weapons ? HeirloomPool::Weapons : HeirloomPool::Armor, offers) ||
            (!weapons && !AppendStock(player, HeirloomPool::Accessories, offers)))
        {
            player->GetSession()->SendNotification("The armory records are unavailable.");
            player->PlayerTalkClass->CloseGossip();
            return;
        }

        // Keep the armorer's catalog grouped even when pieces appear in red.
        if (weapons)
            std::stable_partition(offers.begin(), offers.end(), [](Offer const& offer) { return offer.trained; });
        PrimeOfferCache(player, offers);
        for (size_t begin = 0; begin < offers.size(); begin += ItemsPerBatch)
        {
            nlohmann::json items = nlohmann::json::array();
            size_t end = std::min(begin + ItemsPerBatch, offers.size());
            for (size_t i = begin; i < end; ++i)
            {
                Offer const& offer = offers[i];
                nlohmann::json extCost = nlohmann::json::array();
                if (offer.price)
                {
                    extCost.push_back({
                        { "type", 1u },
                        { "value", offer.price },
                        { "amount", offer.priceCount }
                    });
                }
                items.push_back({
                    { "id", offer.family },
                    { "item_id", offer.entry },
                    { "cost", 0u },
                    { "count", 1u },
                    { "ext_cost", std::move(extCost) },
                    { "ext_cost_count", offer.price ? 1u : 0u },
                    { "can_use", offer.canUse }
                });
            }
            nlohmann::json batch = {
                { "command", "itemBatch" },
                { "items", std::move(items) }
            };
            player->SendAddonMessage(MerchantPrefix, batch.dump().c_str());
        }
        SendCurrency(player, "show");
    }

    enum HeirloomBotGossip : uint32
    {
        GOSSIP_CAT_WEAPONS_1H = 10,
        GOSSIP_CAT_WEAPONS_2H = 20,
        GOSSIP_CAT_WEAPONS_RANGED = 30,
        GOSSIP_CAT_ARMOR_PLATE = 40,
        GOSSIP_CAT_ARMOR_MAIL = 50,
        GOSSIP_CAT_ARMOR_LEATHER = 60,
        GOSSIP_CAT_ARMOR_CLOTH = 70,
        GOSSIP_CAT_ACCESSORIES = 80,
        GOSSIP_BUY_FAMILY_BASE = 1000000
    };

    void Buy(Player* player, bool weapons, uint32 family)
    {
        HeirloomPool pool = weapons ? HeirloomPool::Weapons : HeirloomPool::Armor;
        if (!weapons &&
            std::find(HeirloomCatalog::AccessoryFamilies.begin(), HeirloomCatalog::AccessoryFamilies.end(), family) !=
                HeirloomCatalog::AccessoryFamilies.end())
            pool = HeirloomPool::Accessories;

        bool stocked = false;
        HeirloomCatalog::VisitPoolFamilies(pool, [&](uint32 candidate) { stocked = stocked || candidate == family; });
        if (!stocked)
            return;

        WorldSession* session = player->GetSession();
        ItemPrototype const* offer = GetOffer(player, family);
        if (!offer)
            return;
        if (player->CanUseItem(offer) != EQUIP_ERR_OK)
        {
            if (session && !session->IsHeadless())
                session->SendNotification("You lack the training to wield or wear that heirloom.");
            return;
        }

        std::lock_guard<std::mutex> lock(CollectionMutex);
        Collection collection{};
        if (!LoadCollection(player, pool, collection))
        {
            if (session && !session->IsHeadless())
                session->SendNotification("The armory records are unavailable.");
            return;
        }

        bool unlocked = HasUnlocked(collection, family);
        Allowance allowance = GetAllowance(player, collection, pool);
        uint32 units = UnlockCost(pool, *offer);
        bool requireVoucher = sHeirloomConfig.IsTokenRequirementEnabled(player);
        bool usesMail = UsesVouchers();
        bool spendAllowance = requireVoucher && !unlocked;
        bool chargeVoucher = spendAllowance && usesMail;
        uint32 voucher = HeirloomVoucher(pool);

        if (spendAllowance && (!allowance.milestone || allowance.remaining < units))
        {
            if (session && !session->IsHeadless())
            {
                session->SendNotification(units == 2
                    ? "You have not earned enough for a two-handed weapon."
                    : "You have no new choices to spend at this level.");
            }
            return;
        }
        if (chargeVoucher && !player->HasItemCount(voucher, units))
        {
            if (session && !session->IsHeadless())
            {
                if (units == 2)
                    session->SendNotification("Bring two Weaponmaster's Seals from your mailbox or bank.");
                else if (pool == HeirloomPool::Accessories)
                    session->SendNotification("Bring a Curator's Token from your mailbox or bank.");
                else
                    session->SendNotification("Bring the matching voucher from your mailbox or bank.");
            }
            return;
        }

        if (HeirloomMgr::HasOwnedFamily(player, family))
        {
            if (session && !session->IsHeadless())
                session->SendNotification("You already have a copy of that heirloom.");
            return;
        }

        ItemPosCountVec destination;
        InventoryResult error = player->CanStoreNewItem(NULL_BAG, NULL_SLOT, destination, offer->ItemId, 1);
        if (error != EQUIP_ERR_OK)
        {
            player->SendEquipError(error, nullptr, nullptr, offer->ItemId);
            return;
        }

        if (!unlocked && session && session->GetAccountId())
        {
            bool dbOk = true;
            if (requireVoucher)
            {
                size_t bracket = allowance.milestone - 1;
                BracketUsage const& usage = collection.brackets[bracket];
                uint32 shared = collection.perCharacter ? 0 : FindFreeSlot(usage.sharedSlots);
                dbOk = CharacterDatabase.DirectPExecute(
                    "INSERT IGNORE INTO mod_heirloom_account_collection "
                    "(account_id, family, pool, milestone, earner_guid, unlock_slot, shared_slot, unlock_cost) "
                    "VALUES (%u, %u, %u, %u, %u, %u, NULLIF(%u, 0), %u)",
                    session->GetAccountId(), family, static_cast<uint32>(pool), HEIRLOOM_UNLOCK_BRACKETS[bracket].id,
                    player->GetObjectGuid().GetCounter(), FindFreeSlot(usage.characterSlots), shared, units);
            }
            else
            {
                // Free-mode persistence: milestone=0, unlock_slot=family, shared_slot=NULL, unlock_cost=0
                // preserves real token brackets and avoids UNIQUE key collisions in both modes.
                dbOk = CharacterDatabase.DirectPExecute(
                    "INSERT IGNORE INTO mod_heirloom_account_collection "
                    "(account_id, family, pool, milestone, earner_guid, unlock_slot, shared_slot, unlock_cost) "
                    "VALUES (%u, %u, %u, 0, %u, %u, NULL, 0)",
                    session->GetAccountId(), family, static_cast<uint32>(pool),
                    player->GetObjectGuid().GetCounter(), family);
            }

            if (!dbOk)
            {
                if (session && !session->IsHeadless())
                    session->SendNotification("The armory records could not be updated. Please try again.");
                return;
            }
        }

        if (session && !session->IsHeadless())
            SendSingleItemQuery(offer->ItemId, session);
        Item* item = player->StoreNewItem(destination, offer->ItemId, true);
        if (!item)
        {
            if (session && !session->IsHeadless())
                session->SendNotification("The heirloom could not be delivered. Please try again.");
            return;
        }

        player->SendNewItem(item, 1, true, false);
        if (chargeVoucher)
            player->DestroyItemCount(voucher, units, true);
        player->SaveInventoryAndGoldToDB();
        NotifyHeirloomInventoryChanged(player->GetGUIDLow());

        // The stock panel rebuilds offers on open. Keep the current page open;
        // purchases always use the latest collection and voucher state on the server.
        if (session && !session->IsHeadless())
            SendCurrency(player, "update");
    }

    class HeirloomCuratorScript : public CreatureScript
    {
    public:
        HeirloomCuratorScript() : CreatureScript("npc_heirloom_vendor") {}

        bool OnGossipHello(Player* player, Creature* creature) override
        {
            if (!CanShop(player) || !creature || !IsFactionCurator(player, creature->GetEntry()))
            {
                if (player && player->GetSession() && !player->GetSession()->IsHeadless())
                    player->GetSession()->SendNotification("The heirloom armory is currently unavailable.");
                return true;
            }

            bool isBot = HeirloomConfig::IsBotPlayer(player);
            if (isBot)
            {
                player->PlayerTalkClass->ClearMenus();
                bool weapons = IsWeaponShop(creature->GetEntry());
                if (weapons)
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "One-Handed Weapons & Shields (1 Seal)", 0, GOSSIP_CAT_WEAPONS_1H);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Two-Handed Weapons & Staves (2 Seals)", 0, GOSSIP_CAT_WEAPONS_2H);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Ranged Weapons & Off-Hands (1 Seal)", 0, GOSSIP_CAT_WEAPONS_RANGED);
                }
                else
                {
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Plate Armor (1 Writ)", 0, GOSSIP_CAT_ARMOR_PLATE);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Mail Armor (1 Writ)", 0, GOSSIP_CAT_ARMOR_MAIL);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Leather Armor (1 Writ)", 0, GOSSIP_CAT_ARMOR_LEATHER);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Cloth Armor (1 Writ)", 0, GOSSIP_CAT_ARMOR_CLOTH);
                    player->PlayerTalkClass->GetGossipMenu().AddMenuItem(GOSSIP_ICON_VENDOR, "Rings & Trinkets (1 Token)", 0, GOSSIP_CAT_ACCESSORIES);
                }
                player->PlayerTalkClass->SendGossipMenu(HEIRLOOM_MERCHANT_TEXT, creature->GetObjectGuid());
                return true;
            }

            {
                std::lock_guard<std::mutex> lock(ActiveCuratorMutex);
                ActiveCuratorByPlayer[player->GetObjectGuid()] = creature->GetObjectGuid();
            }

            OpenMerchant(player, creature);
            return true;
        }

        bool OnGossipSelect(Player* player, Creature* creature, uint32 /*sender*/, uint32 action) override
        {
            if (!player || !creature || !player->IsAlive() ||
                !CanShop(player) || !IsFactionCurator(player, creature->GetEntry()) ||
                player->GetNPCIfCanInteractWith(creature->GetObjectGuid(), UNIT_NPC_FLAG_GOSSIP) != creature)
            {
                if (player && player->PlayerTalkClass)
                    player->PlayerTalkClass->CloseGossip();
                return true;
            }

            bool weapons = IsWeaponShop(creature->GetEntry());
            if (action >= GOSSIP_BUY_FAMILY_BASE)
            {
                uint32 family = action - GOSSIP_BUY_FAMILY_BASE;
                Buy(player, weapons, family);
                player->PlayerTalkClass->CloseGossip();
                return true;
            }

            player->PlayerTalkClass->ClearMenus();
            std::vector<uint32> targets;
            HeirloomPool menuPool = weapons ? HeirloomPool::Weapons : HeirloomPool::Armor;

            if (weapons && action == GOSSIP_CAT_WEAPONS_1H)
            {
                for (uint32 fam : HeirloomCatalog::WeaponFamilies)
                {
                    if (ItemPrototype const* proto = GetOffer(player, fam))
                        if (proto->InventoryType != INVTYPE_2HWEAPON &&
                            proto->InventoryType != INVTYPE_RANGED &&
                            proto->InventoryType != INVTYPE_RANGEDRIGHT &&
                            proto->InventoryType != INVTYPE_THROWN &&
                            proto->InventoryType != INVTYPE_HOLDABLE)
                            targets.push_back(fam);
                }
            }
            else if (weapons && action == GOSSIP_CAT_WEAPONS_2H)
            {
                for (uint32 fam : HeirloomCatalog::WeaponFamilies)
                {
                    if (ItemPrototype const* proto = GetOffer(player, fam))
                        if (proto->InventoryType == INVTYPE_2HWEAPON)
                            targets.push_back(fam);
                }
            }
            else if (weapons && action == GOSSIP_CAT_WEAPONS_RANGED)
            {
                for (uint32 fam : HeirloomCatalog::WeaponFamilies)
                {
                    if (ItemPrototype const* proto = GetOffer(player, fam))
                        if (proto->InventoryType == INVTYPE_RANGED ||
                            proto->InventoryType == INVTYPE_RANGEDRIGHT ||
                            proto->InventoryType == INVTYPE_THROWN ||
                            proto->InventoryType == INVTYPE_HOLDABLE)
                            targets.push_back(fam);
                }
            }
            else if (!weapons && action >= GOSSIP_CAT_ARMOR_PLATE && action <= GOSSIP_CAT_ARMOR_CLOTH)
            {
                size_t matIdx = (action - GOSSIP_CAT_ARMOR_PLATE) / 10;
                if (matIdx < HeirloomCatalog::ArmorGroups.size())
                {
                    for (uint32 first : HeirloomCatalog::ArmorGroups[matIdx])
                        if (first)
                            for (uint32 piece = 0; piece < HeirloomCatalog::ArmorPiecesPerGroup; ++piece)
                                targets.push_back(first + piece * 100);
                }
            }
            else if (!weapons && action == GOSSIP_CAT_ACCESSORIES)
            {
                menuPool = HeirloomPool::Accessories;
                for (uint32 acc : HeirloomCatalog::AccessoryFamilies)
                    targets.push_back(acc);
            }
            else
            {
                player->PlayerTalkClass->CloseGossip();
                return true;
            }

            Collection collection{};
            bool collectionLoaded = false;
            {
                std::lock_guard<std::mutex> lock(CollectionMutex);
                collectionLoaded = LoadCollection(player, menuPool, collection);
            }

            bool requireVoucher = sHeirloomConfig.IsTokenRequirementEnabled(player);
            bool usesMail = UsesVouchers();

            for (uint32 fam : targets)
            {
                if (ItemPrototype const* proto = GetOffer(player, fam))
                {
                    if (player->CanUseItem(proto) == EQUIP_ERR_OK)
                    {
                        bool unlocked = collectionLoaded && HasUnlocked(collection, fam);
                        uint32 cost = UnlockCost(menuPool, *proto);
                        std::string label = proto->Name1;
                        if (!requireVoucher || unlocked)
                            label += " (Free)";
                        else if (cost == 2)
                            label += usesMail ? " (2 Seals)" : " (2 Choices)";
                        player->PlayerTalkClass->GetGossipMenu().AddMenuItem(
                            GOSSIP_ICON_VENDOR, label.c_str(), 0, GOSSIP_BUY_FAMILY_BASE + fam);
                    }
                }
            }

            player->PlayerTalkClass->SendGossipMenu(HEIRLOOM_MERCHANT_TEXT, creature->GetObjectGuid());
            return true;
        }
    };

    class HeirloomMerchantProtocol : public ServerScript
    {
    public:
        HeirloomMerchantProtocol() : ServerScript("mod-twow-heirloom_merchant", {SERVERHOOK_CAN_PACKET_RECEIVE}) {}

        bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
        {
            if (!session || packet.GetOpcode() != CMSG_MESSAGECHAT || packet.size() < 8 || packet.size() > 512 ||
                session->PlayerLoading() || session->PlayerLogout())
                return true;

            Player* player = session->GetPlayer();
            if (!player || !player->IsInWorld())
                return true;

            WorldPacket request(packet);
            uint32 type, language;
            request >> type >> language;
            if (type != CHAT_MSG_GUILD || language != static_cast<uint32>(LANG_ADDON))
                return true;

            if (request.rpos() >= request.size())
                return true;
            uint8 const* start = request.contents() + request.rpos();
            size_t remaining = request.size() - request.rpos();
            if (!std::memchr(start, '\0', remaining))
                return true;

            std::string payload;
            request >> payload;
            constexpr size_t prefixLength = sizeof(MerchantRequest) - 1;
            if (payload.compare(0, prefixLength, MerchantRequest) != 0)
                return true;

            ObjectGuid curatorGuid;
            {
                std::lock_guard<std::mutex> lock(ActiveCuratorMutex);
                auto it = ActiveCuratorByPlayer.find(player->GetObjectGuid());
                if (it != ActiveCuratorByPlayer.end())
                    curatorGuid = it->second;
            }

            Creature* creature = curatorGuid ? player->GetNPCIfCanInteractWith(curatorGuid, UNIT_NPC_FLAG_GOSSIP) : nullptr;
            if (!creature || !IsCurator(creature->GetEntry()))
                return true;
            if (!CanShop(player) || !player->IsAlive() || !IsFactionCurator(player, creature->GetEntry()))
                return false;

            nlohmann::json message = nlohmann::json::parse(payload.c_str() + prefixLength, nullptr, false);
            if (message.is_discarded() || !message.is_object() || !message.contains("command") ||
                !message["command"].is_string())
                return false;

            std::string const command = message["command"].get<std::string>();
            bool weapons = IsWeaponShop(creature->GetEntry());
            if (command == "show")
            {
                HeirloomCuratorMail::Notify(player);
                SendStock(player, weapons);
            }
            else if (command == "buy" && message.contains("idx") && message["idx"].is_number_unsigned())
                Buy(player, weapons, message["idx"].get<uint32>());
            else if (command == "update")
                SendCurrency(player, "update");

            return false;
        }
    };
}

bool GetHeirloomVoucherAllowance(Player* player, HeirloomVoucherCounts& counts)
{
    std::lock_guard<std::mutex> lock(CollectionMutex);
    for (HeirloomPool pool : HEIRLOOM_POOLS)
    {
        Collection collection{};
        if (!LoadCollection(player, pool, collection))
            return false;
        Allowance allowance = GetAllowance(player, collection, pool);
        uint64 uncollected = 0;
        HeirloomCatalog::VisitPoolFamilies(pool, [&](uint32 family)
        {
            if (!HasUnlocked(collection, family))
                if (ItemPrototype const* item = GetOffer(player, family))
                    uncollected += UnlockCost(pool, *item);
        });
        counts[HeirloomPoolIndex(pool)] = static_cast<uint32>(std::min(allowance.remaining, uncollected));
    }
    return true;
}

void AddHeirloomCuratorScripts()
{
    new HeirloomCuratorScript();
    new HeirloomMerchantProtocol();
}
