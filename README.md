# Turtle WoW Heirlooms

Earn armor, weapon, and accessory choices through leveling, then redeem them at curators near the Stormwind and Orgrimmar banks. New unlocks join an account-wide collection and can be claimed by eligible alts. Equipment scales within the configured level cap.

## Install

1. Place this repository at `modules/mod-twow-heirloom` in your `tortoise-wow` source tree. Select static linkage with `-DMODULE_MOD_TWOW_HEIRLOOM=static` in your normal server build.
2. Install [the configuration template](conf/mod-twow-heirloom.conf.dist) as `modules/mod-twow-heirloom.conf` beside your active world server configuration. Review its defaults before startup.
3. Back up the affected databases. Apply the relevant [SQL files](data/sql) in filename order to the World and Characters databases if you manage module SQL manually. If you use the core module updater, include this module and verify the migrations in the startup log.
4. Deploy the rebuilt world server and start it after completing the database and configuration setup.

## Use

Look for voucher mail as your character reaches the configured award levels. The merchants use the built-in token merchant UI in Turtle WoW client `1.18.1.7979`. By default, each character earns their own allowance.

World SQL installs the items and merchant data. Characters SQL creates the collection storage. If the module’s enabled fallback importer installs missing World data at startup, restart once to load it.

## VMaNGOS Compatibility

- Uses `std::unique_ptr<QueryResult>`, `nlohmann/json.hpp`, `Item::IsBag()` before `static_cast<Bag*>`, a local `SendSingleItemQuery` helper (`HandleItemQuerySingleOpcode`), and per-player active curator GUID tracking in `HeirloomCuratorScript.cpp`.

## Database Setup (VMaNGOS)

`Database.AutoUpdate.Enabled = 1` in `mangosd.conf` does **not** auto-import this module's SQL files automatically from `Server\bin` unless `Heirloom.Database.SqlPath` points to the world SQL directory. Manually import:
- `data/sql/character/*.sql` into your `characters` database
- `data/sql/world/*.sql` into your `mangos` (world) database

## License

This module is licensed under the **GNU General Public License v2 or later (`GPL-2.0-or-later`)**, matching `Ildourol/core`. See [LICENSE](LICENSE) for the full text.
