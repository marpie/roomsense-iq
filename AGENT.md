# AGENT.md — RoomSense IQ

RoomSense IQ is an ESP32-S3 multi-sensor presence/air-quality device. This repo holds two **independent, non-interoperable** codebases plus hardware design files. Do not assume a change in one half affects the other.

- `firmware/` — ESP-IDF (C) firmware for the ESP32-S3 device.
- `home assistant dashboard source code/` — Home Assistant config, Lovelace dashboard, custom cards, and pyscript generators (the consumer of the device's MQTT data).
- `Schematic/`, `enclosure/` — KiCad PDF schematic and STEP/STL CAD files. Binary/non-code; do not edit programmatically.

The firmware and HA dashboard talk **only** over MQTT using Home Assistant's MQTT Discovery convention (`homeassistant/<component>/...` topics). There is no shared build, no shared language, no RPC. Treat the MQTT topic/payload contract as the integration boundary.

This repo is a fork of `roomsense/roomsense-iq`. Community fixes are cherry-picked from the `tofurky/roomsense-iq` `community` branch, and `CHANGELOG.md` tracks the delta vs upstream — keep it updated for fork-only changes.

## Firmware — Stack & Version Constraints

- **Target chip: `esp32s3` only.** Build will not produce a correct image for any other target.
- **ESP-IDF `release-v4.4`.** CI pins this exact branch. Do NOT use IDF v5.x APIs (driver/i2c, `esp_event` changes, etc.) — they will not compile or will behave differently. Match the v4.4 API surface of existing code.
- Flash size 8MB; custom partition table (`firmware/partitions.csv`) with **dual OTA** slots (`ota_0`/`ota_1`, 3MB each) + NVS. Keep app image under the 3MB slot size.
- Sensor drivers depend on the **`esp-idf-lib` git submodule** (`firmware/esp-idf-lib`, from UncleRus). It is wired in via `EXTRA_COMPONENT_DIRS` in `firmware/CMakeLists.txt`. Always clone/build with submodules.

## Firmware — Executable Commands

Run all firmware commands from `firmware/` with an ESP-IDF v4.4 environment sourced (`. $IDF_PATH/export.sh`).

```bash
# One-time: fetch the sensor-lib submodule (CI uses recursive checkout)
git submodule update --init --recursive

idf.py set-target esp32s3        # required before first build
idf.py build                     # produces build/project.bin / project.elf
idf.py -p <PORT> flash monitor   # flash + serial console
idf.py menuconfig                # edit sdkconfig (committed; sdkconfig.old is gitignored)
```

**No working `idf.py`? (e.g. host Python is 3.11+ and the v4.4 installer can't make its venv) — build in the CI-identical Docker image.** Note the Docker-in-Docker gotcha: bind mounts are resolved by the host daemon and won't see this workspace, so copy the tree in with `docker cp`:
```bash
docker run -d --name idfbuild --entrypoint sleep espressif/idf:release-v4.4 infinity
docker cp firmware/. idfbuild:/project
docker exec -w /project idfbuild bash -c \
  "git config --global --add safe.directory '*'; . /opt/esp/idf/export.sh >/dev/null 2>&1; idf.py build"
docker rm -f idfbuild
```

The build is **not** `-Werror`; the tree carries ~55 pre-existing warnings. Judge the *delta* you introduce, not the absolute count.

CI (`.github/workflows/esp-idf.yaml`) builds via `espressif/esp-idf-ci-action@v1` (`esp_idf_version: release-v4.4`, `target: esp32s3`) and, on tag pushes (`refs/tags/*`), publishes a draft GitHub release of `roomsense_<tag>.bin/.elf` + SHA256SUMS.

## Firmware — Architecture (non-obvious)

- **One global shared state struct.** `roomsense_iq roomsense_iq_shared` (defined/initialized in `main/main.c`, declared `extern` in `main/tasks_common.h`) is the central blackboard. Almost every task reads/writes it. New sensor data flows through a typed sub-struct here, not through return values.
- **Task-per-subsystem (FreeRTOS).** Each `components/<x>/` exposes a `<x>_task_start()` called from `app_main`. Stack sizes, priorities, and **core affinity** are all hard-coded as `#define`s in `main/tasks_common.h` — change them there, not at the call site.
- **Component dependency layering is circular-ish via the `main` dir.** Every component's `CMakeLists.txt` does `INCLUDE_DIRS "include" "../../main"` so it can see `tasks_common.h`. `ha_mqtt` `REQUIRES` most sensor components; some sensor components (e.g. `ld2410`) `REQUIRES ha_mqtt` back. When adding a component, replicate this pattern or the build breaks on missing includes.
- **Sensors present:** LD2410 mmWave radar (presence/distance, macro+micro bins), PIR (`pir-sensor`), SCD4x (CO₂/temp/humidity), SHT30 & SHT21 (temp/humidity), SGP40 (VOC index), MPM10 (PM1/2.5/10), Adafruit-161 (`adafruit-161`, light), `co_sensor` (TGS5141 CO), plus `direction-detection`, `rgb_led`, `watchdog`, and `utilities` (shared `moving_average_*` helpers used by `ld2410`/`adafruit-161`).
- **Web UI is embedded in flash.** `main/webpage/` assets are `EMBED_FILES` in `main/CMakeLists.txt` and served by `http_server.c`. Edit the source files under `webpage/`; adding a new asset requires also adding it to `EMBED_FILES`.
- **HTTP server has no global middleware.** Each endpoint is registered individually in `http_server.c` and in `dashboard.c`'s `start_dashboard_server_component`. Adding an endpoint means registering a `httpd_uri_t` **and** bumping `config.max_uri_handlers`. The front-end passes parameters as custom `my-*` request headers (e.g. `my-connect-host`), not form bodies — follow that convention.
- **Optional dashboard auth (`main/auth.c` / `auth.h`).** Opt-in session-cookie auth, enforced only once a dashboard password is set. Every config/data/HTML handler invokes the `REQUIRE_AUTH` / `REQUIRE_AUTH_PAGE` macro, and the `/ws` handshake checks the cookie. **Any new handler that exposes data or changes state must call `REQUIRE_AUTH`, or it is an auth bypass.** Sessions are RAM-only (dropped on reboot); traffic is plain HTTP (LAN-only protection, not against a sniffer).
- **`/ws` is bidirectional and carries config writes.** Inbound frames go through `parse_sliders_values` → `sliders_changed_cb` (threshold/calibration changes), not just telemetry — so it is contract- and security-relevant, and is auth-gated.
- **Persistence is NVS, not a filesystem.** Two namespaces: `nvs_storage` (AP key, STA creds, MQTT creds, dashboard login creds, occupancy) and `net_config` (`AP_STATE`, `LED_STATE`, location `dev_loc_tag`, `ipType`). Reuse the existing `app_nvs_*` helpers and match the namespace a given key already uses.
- **MQTT discovery** is generated in `components/ha_mqtt/esp_discovery.c` using `homeassistant/<sensor|binary_sensor|light|button>/...` topics. This is the contract the HA side parses — changing entity/topic names breaks the dashboard generators.
- **OOM self-heal:** `app_main` restarts the chip if free heap drops below 60000 bytes (after persisting occupancy). The watchdog timeout is `WDT_TIMEOUT_SEC` (40s).

## Home Assistant Dashboard — Stack & Constraints

- Plain Home Assistant YAML config + **pyscript** custom component (`custom_components/pyscript/`, release 1.4.0) which runs Python as HA services. `configuration.yaml` sets `pyscript: allow_all_imports: true`.
- Custom Lovelace cards (apexcharts, button-card, mini-graph, slider-entity-row, etc.) live in `cards/` and are served from `www/cards/` (resources registered in `configuration.yaml` under `lovelace.resources`).
- **`dashboards.yaml` is generated, not authored.** `dash-design.yaml` is the per-sensor template containing placeholder tokens `newIdHere` and `changeTabId`; `pyscript/code_generator.py` (service `generate_sensors_dash`) clones it once per discovered sensor id and writes `dashboards.yaml`. Edit `dash-design.yaml`, never `dashboards.yaml` directly — it is overwritten on HA start (see `packages/generate_dash_automation.yaml`).
- Sensor ids are discovered dynamically by the `sensorids` template sensor in `configuration.yaml`, which regex-matches `binary_sensor.roomsense_pir_*` entity ids created by MQTT discovery.
- `get.sh` / `get-all.sh` pull the canonical `packages/`, `pyscript/`, and `cards/` content from `https://github.com/roomsensr/install.git` — the files in this repo are a vendored snapshot of that installer.

## Boundaries

### Always Do
- Build/test firmware against **ESP-IDF v4.4 + esp32s3**, with submodules initialized.
- Route new firmware sensor state through `roomsense_iq_shared` and declare task tuning constants in `tasks_common.h`.
- Keep MQTT entity/topic names in sync across `components/ha_mqtt/esp_discovery.c` and the HA template/pyscript code if you touch either.
- Edit `dash-design.yaml` (the template); regenerate `dashboards.yaml` via the pyscript service.
- Gate every new data/config HTTP handler with `REQUIRE_AUTH`/`REQUIRE_AUTH_PAGE`, and bump `max_uri_handlers` when registering new endpoints.
- Record fork-only changes in `CHANGELOG.md` (the delta vs upstream `roomsense/roomsense-iq`).

### Ask First
- Bumping the ESP-IDF version, changing the target chip, or editing `partitions.csv` / `sdkconfig` (affects OTA layout and field-deployed devices).
- Adding firmware components or external dependencies (must wire `EXTRA_COMPONENT_DIRS` / `REQUIRES` / `INCLUDE_DIRS` correctly).
- Changing MQTT topic structure or HA entity names (breaks the device↔dashboard contract).

### Never Do
- Never hand-edit `dashboards.yaml` — it is regenerated and your changes are lost.
- Never edit the schematic (`Schematic/*.pdf`) or enclosure CAD (`enclosure/*.stl/.step`) as text.
- Never use ESP-IDF v5.x APIs or assume a non-S3 target.
- Never commit secrets — MQTT/WiFi credentials are entered at runtime (stored in NVS), not checked in. `Kconfig.projbuild` SSID/password defaults are placeholders only.
- Never add a config or telemetry HTTP endpoint without an auth check.
- Do not edit files under `firmware/esp-idf-lib/` (git submodule) or `custom_components/pyscript/` (vendored 3rd-party component).
