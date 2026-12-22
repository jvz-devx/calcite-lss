# calcite-lss

**LOD Server Support (Voxy / LSS protocol v20)** server plugin for [Calcite](https://github.com/ellipog/calcite) (`calcite_v1` API 1.7), written in pure safe [Calx](https://calxlang.com).

Enables clients running **LOD Server Support (LSS)** / **Voxy Server Side (VSS)** (alongside [Voxy](https://modrinth.com/mod/voxy), Xaero's World Map, or JourneyMap) to stream distant terrain out to hundreds of chunks, receive live dirty-column updates, validate caches via region summaries, and render **Far Players** beyond vanilla render distance.

> Unofficial server-side port for Calcite based on the MIT-licensed [VoX/lod-server-support](https://github.com/VoX/lod-server-support) protocol v20 wire specification. Not affiliated with or endorsed by VoX or MCRcortex.

## Features

- **LSS Protocol v20 (`lss:*`):** Full cross-version identity-encoded wire protocol (`serverDataVersion = 5141` for Minecraft Java 26.4.1), compatible with LSS/VSS clients (`v0.10`–`v0.25+`), including `CAPABILITY_ZSTD_COLUMNS`, `CAPABILITY_FAR_PLAYERS`, and `CAPABILITY_MAP_POLICY` (`deny_map_ingestion` + `off_reason` flags).
- **26.4 Per-Block & Legacy Biome Support:** Transcodes Anvil chunk NBT (`chunk_nbt_read`) straight into canonical LSS v20 section arrays, automatically handling both 64-cell (`4×4×4`) and Minecraft 26.4's 4096-per-block biome containers (center-of-cell `4q+2` reduction), exact `nonEmptyBlockCount`/`fluidCount`, and boundary-light band filtering.
- **Persistent SQLite LOD Cache (`async_sql`):** Automatically caches every loaded chunk (`chunk_load`, including `/pregen`) as Zstd-1 compressed v20 blobs in `plugins/lss/plugin.sqlite` alongside per-region timestamps (`region_stamps`). Distant chunks are served off-tick from SQLite (`COLUMN_SOURCE_STORE`) without loading chunks into memory.
- **In-Memory Fast Path & On-Demand Loading:** Loaded chunks in the player's region are served directly from memory (`COLUMN_SOURCE_IN_MEMORY`); uncached columns trigger budgeted `terrain_request` loads when `generation_enabled = true`.
- **Live Dirty Column Broadcasts:** Tracks `block_break`, `block_place`, `explosion`, `piston_move`, and `falling_block_land`, refreshes the SQLite cache, and broadcasts `lss:dirty_columns` on a configurable cadence.
- **Region Summaries & Stamped `up_to_date`:** Serves `lss:region_summary_req` -> `lss:region_summary` from SQLite `region_stamps` and emits `lss:col_stamps` alongside `RESPONSE_UP_TO_DATE`.
- **Far Players:** Implements `lss:far_player_prefs`, `lss:far_player_roster`, and `lss:far_player_updates` honoring `far_players_mode` (`off`, `opt_in`, `on`, `required`), `lss.farplayers.hidden`, spectators, and distance bounds.
- **Zero `unsafe`:** Compiles cleanly with `calx build --plugin --release` (`--safe-only` + `--fuel`), blessing only `calcite.abi`.

## Compatibility

| Component | Requirement |
| --- | --- |
| Server | Calcite (Minecraft Java 26.4.1, `calcite_v1` API 1.7) |
| Client mod | [LOD Server Support](https://modrinth.com/plugin/lod-server-support) / [Voxy Server Side](https://modrinth.com/plugin/voxy-server-side) (protocol v20) |
| Client renderer | [Voxy](https://modrinth.com/mod/voxy) (once 26.4 build is available) and/or Xaero's World Map / JourneyMap (works immediately on 26.4.1) |

## Installation

1. Build or download `lss.calcite` and place it in your Calcite server's `plugins/` folder.
2. Grant the `modded_clients` and `console` capabilities in `plugins/capabilities.toml` (`console` is used for `/lsslod pregen` sliding `forceload` windows):

```toml
[plugins.lss]
grant = ["modded_clients", "console"]
```

3. Start Calcite. The plugin generates `plugins/lss/config.toml` and initializes `plugins/lss/plugin.sqlite`.
4. *(Optional)* Run `/lsslod pregen <radius> [overworld|nether|end]` to pre-warm your SQLite LOD cache around `(0, 0)`.

## Commands & Permissions

| Command | Permission | Description |
| --- | --- | --- |
| `/lsslod pregen <radius> [dim]` | `lss.admin` (OP) | Spiral-pregenerate and cache LODs around `(0, 0)` (radius in chunks `1..512`, optional `overworld`/`nether`/`end`) |
| `/lsslod pregen status` | `lss.admin` (OP) | Show active/last LOD pregen progress, rate, and cached `storeRows` |
| `/lsslod pregen stop` | `lss.admin` (OP) | Cancel an active LOD pregen |
| `/lsslod diag` (`/vsslod diag`) | `lss.admin` (OP) | Show config, protocol version, pregen status, dirty queue, and SQLite row count |
| `/lsslod stats` (`/vsslod stats`) | `lss.admin` (OP) | Show diagnostic & transfer overview |
| `/lsslod reload` (`/vsslod reload`) | `lss.admin` (OP) | Push updated `lss:session_config` to all connected clients |
| `/lsslod clearcache` (`/vsslod clearcache`) | `lss.admin` (OP) | Wipe SQLite `lod_columns` cache |
| `/lsslod help` | `lss.admin` (OP) | Show command usage |

Additional permissions:
- `lss.use` — required when `require_permission = true` in `config.toml`.
- `lss.farplayers.hidden` — hides the player from Far Players when `far_players_hide_permission_holders = true`, or allows opting out in `far_players_mode = "required"`.

## Configuration (`plugins/lss/config.toml`)

```toml
enabled = true
lod_distance_overworld = 512
lod_distance_nether = 64
lod_distance_end = 512
lod_distance_default = 256
generation_enabled = true
zstd_columns = true
deny_map_ingestion = false
require_permission = false
show_permission_refusal = false
max_columns_per_batch_per_player = 32
max_gen_tickets_per_batch = 4
dirty_broadcast_interval_ticks = 200
far_players_mode = "on" # "off" | "opt_in" | "on" | "required"
far_players_hide_permission_holders = false
far_players_max_blocks = 2048
far_players_min_blocks = 128
far_players_cadence_ticks = 10
far_players_send_spectators = false
cache_on_chunk_load = true
pregen_tile_size = 3
pregen_window_size = 11
pregen_chunks_per_tick = 25
```

`/lsslod pregen <radius> [dim]` slides double-buffered `11x11`-chunk (`121`-chunk) `forceload` windows outward in spiral order, encodes chunks at an adaptive per-tick budget (default `25` chunks/tick when idle, automatically throttled when players are online or server ticks slow down) using batched multi-row SQLite `INSERT`s and periodic `COMMIT`s, verifies every chunk in the window has a row in `lod_columns` (including chunks already loaded around online players or after `/lsslod clearcache`), and immediately releases all `forceload` windows when done (and on `/lsslod pregen stop`).

## Building & Testing

```bash
# Unit & wire-parity tests (with Calx leak checker)
CALX_LEAKS=1 calx run --release tests/wire_test.calx
CALX_LEAKS=1 calx run --release tests/adversarial_test.calx

# Build native --safe-only plugin & package .calcite bundle
./tools/package.sh

# C dlopen ABI host E2E test against dist/liblss.so
gcc -O2 -Wall -Wextra -I../calcite-main/plugins/sdk/include tests/abi_host_test.c -o build_abi_host_test -ldl
./build_abi_host_test
```

## License

MIT — see [LICENSE](LICENSE).
