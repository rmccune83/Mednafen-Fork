# Saturn GPU renderer: Batocera install plan (L5)

Status, 2026-12-05: installer written (`tools/batocera/` in the libretro tree, uncommitted) and tested against a fake Batocera root; then run by the user on their Batocera box, where the HW core played several games and looked good (which of the tests below were run was not recorded). Research 2026-12-04, rechecked against the `batocera-44` tag on 2026-12-05. Read the handoff first: [ss-gpu-renderer-libretro-port.md](ss-gpu-renderer-libretro-port.md). This file is the plan for its step 3.

## Goal

Install the "Beetle Saturn HW" core (`mednafen_saturn_hw_libretro`) on Batocera v44, x86_64, with one `curl ... | bash` run from Batocera's xterm. The core must appear as an extra Saturn choice in the emulator/core options of a game. The stock core and every existing emulator stay as they are. The model is [batocera-switch](https://github.com/foclabroc/batocera-switch), which does the same for Switch emulators.

## Findings

Batocera v44 itself has not been checked on a box yet. The findings come from Batocera's `master` branch (as read on 2026-12-04), the batocera-switch repo, and the Batocera wiki. Each one needs confirming on a v44 box (see "Box checks").

Rechecked on 2026-12-05 against the `batocera-44` tag (17 Nov 2026) and the EmulationStation commit it pins (`04b2a9e6`). Everything below still holds, and these were added:

- **The fallback also deletes the setting.** When the chosen core's `.so` or `.info` is missing, the launcher logs `libretro core <core> is not installed, using <default> instead` to `/userdata/system/logs/batocera-launch.log` (overwritten at each launch), and removes the matching `saturn.core=` line from `/userdata/system/batocera.conf`.
- **Overlays replace whole elements.** For a system with the same `<name>`, each child element in an `es_systems_*.cfg` overlay replaces the stock one; `<emulators>` is replaced as a block, not merged. So the overlay must carry the whole stock Saturn emulator list. A user `es_systems_custom.cfg` or `es_systems.cfg` becomes the base list and hides the stock one: never write those. The stock list is generated as `<emulators><emulator name="libretro"><cores><core default="true">beetle-saturn</core>...`; the stock file is `/usr/share/emulationstation/es_systems.cfg`.
- **No allow-list.** The launcher checks only that the `.so` and `.info` exist, and reads `savestate` and `savestate_features` from the `.info`. A core id with no entry point gets the base `Core` class (no Saturn pad, crosshair or wheel handling, RetroAchievements off).
- **Core options survive.** The launcher rewrites `/userdata/system/configs/retroarch/cores/retroarch-core-options.cfg` at each launch from what it read, so options set in RetroArch's Quick Menu stay. `batocera.conf` can also set them: `saturn.retroarchcore.<key>=<value>`, per game `saturn["<rom file>"].retroarchcore.<key>=...`.
- **`curl http://127.0.0.1:1234/reloadgames`** makes EmulationStation re-read `es_systems.cfg` and the overlays (batocera-switch uses it too).
- **Services.** `/userdata/system/services/<name>`, called with `start`, `stop` or `status`; the name must match `^[_[:alpha:]][_[:alpha:][:digit:]]*$` (no hyphens), so the service is `mednafen_saturn_hw`. `batocera-services enable <name>` adds it to `system.services`; the code that starts enabled services at boot was not found in the source, so the reboot test matters.
- **The stock package already builds `mednafen_saturn_hw_libretro.so`** (upstream's GL build name) and installs it as `beetle-saturn_libretro.so`, so our id does not collide on the box. The installer refuses if anything else is at our paths.
- batocera-switch (for ideas): version from `batocera-es-swissknife --version | grep -oE '^[0-9]+'`, `dialog` for its UI, one link into `/usr/bin` recreated by a boot service, no `batocera-save-overlay`, no checksums, no uninstaller.

- **Core files are looked up at fixed paths.** Batocera loads `/usr/lib/libretro/<core>_libretro.so` and requires `/usr/share/libretro/info/<core>_libretro.info`. Both must exist. Sources: [core.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/core.py), [libretro_info.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/libretro_info.py).
- **A missing core falls back silently.** If the chosen libretro core is not installed, Batocera logs a warning and runs its default core instead ([emulator.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/emulator.py), lines 154 to 162). A broken install looks like it works and runs stock Saturn. Every test must check which core actually ran.
- **The stock core is `beetle-saturn`.** Batocera builds it from `libretro/beetle-saturn-libretro` at a pinned commit and installs it as `/usr/lib/libretro/beetle-saturn_libretro.so` ([package files](https://github.com/batocera-linux/batocera.linux/tree/master/package/batocera/emulators/retroarch/libretro/libretro-beetle-saturn)). This corrects the earlier note that it ships `mednafen_saturn`.
- **The Saturn launcher is picked by core name.** Saturn-specific behaviour (3D pad type, light-gun crosshair, wheel) is a launcher class registered as an entry point under the core's name ([load.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/load.py); [pyproject.toml](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/pyproject.toml), line 19). A core with another name gets the generic class and loses that behaviour.
- **The Saturn emulator list is built into the image.** `es_systems.cfg` is generated at build time from package metadata ([es_systems.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-es-system/batocera_es_system/es_systems.py)). A userdata install has to supply its own list.
- **Overlays.** EmulationStation reads `/userdata/system/configs/emulationstation/es_systems_<name>.cfg` as an overlay on the stock `es_systems.cfg` ([Batocera wiki](https://wiki.batocera.org/emulationstation:customize_systems)). The wiki says only changed fields are needed. It dates from 2022 and its version markers are placeholders. How `<emulators>` merges is unverified; copying the full stock Saturn block is safe either way.
- **batocera-switch, the pattern to copy.** [switch-install.sh](https://github.com/foclabroc/batocera-switch/blob/main/system/switch/extra/switch-install.sh) reads the Batocera major version and dispatches. For 42 to 44 it runs [newswitch.sh](https://github.com/foclabroc/toolbox/blob/main/app/newswitch.sh). That script writes [es_systems_switch.cfg](https://github.com/foclabroc/batocera-switch/blob/main/system/configs/emulationstation/es_systems_switch.cfg) under `/userdata/system/configs/emulationstation/`, creates `/userdata/system/services/custom_service`, runs `batocera-services enable custom_service`, and symlinks into `/usr/bin` at runtime. So runtime writes to `/usr` plus a boot service are a working pattern on 42+ for them. Their README requires EXT4 or BTRFS for userdata (symlinks). They bundle their own `xmlstarlet`, so Batocera may not have one.

## Plan A: curl install (proposed first)

1. **Box checks** (below) and the core id decision.
2. **Linux core build (L2).** Done 2026-12-05 in WSL2 Ubuntu 26.04 (log entry L2): EGL path runs, fallback without EGL works. Built there, the `.so` needs only `libc.so.6` (no libstdc++) but `GLIBC_2.38` (only `__isoc23_strto*`, from 26.04's headers; everything else is at most 2.34). Batocera 44 ships glibc 2.43 (tag `batocera-44`, Batocera's Buildroot fork at `5054e58`: `GLIBC_VERSION = 2.43-27-g4070d808`, the same as Buildroot 2026.05; Batocera does not override it), so a build from Ubuntu 26.04 (glibc 2.43) loads there as it is. The stack is not executable (`GNU_STACK` is `RW`), which glibc 2.41 and newer require of a library loaded with `dlopen`. `ldd --version` in the box checks confirms it on the box.
3. **Core id `mednafen_saturn_hw`.** The Makefile already produces `mednafen_saturn_hw_libretro.so` and `mednafen_saturn_hw_libretro.info`, which match Batocera's lookup. The stock `beetle-saturn` is untouched.
4. **Release.** A GitHub release on the beetle-saturn-libretro repo, from a tag, with the `.so`, the `.info` and SHA-256 sums. `origin/master` is `c787447` on 2026-12-04; the tag should point at a commit that is pushed.
5. **Installer** (bash, same shape as switch-install):
   - a. Refuse unless the box is Batocera 44 on x86_64 (`batocera-info`, `batocera-es-swissknife --version`).
   - b. Download the release and check the SHA-256. No BIOS in the payload. (First version: the user copies the `saturn-hw` folder over the network share; the SHA-256 sums are checked the same way. Download comes with the release.)
   - c. Install the files under `/userdata/system/mednafen-saturn-hw/`.
   - d. Link `/usr/lib/libretro/mednafen_saturn_hw_libretro.so` and `/usr/share/libretro/info/mednafen_saturn_hw_libretro.info` to those copies.
   - e. Write `/userdata/system/configs/emulationstation/es_systems_saturn_hw.cfg`. Take the Saturn `<system>` block from the stock `es_systems.cfg`, found by path rather than hard-coded, and add `<core>mednafen_saturn_hw</core>` to the libretro emulator's cores. Leave out `<command>` and change no defaults. Use `python3` for the XML.
   - f. Add a boot service at `/userdata/system/services/mednafen_saturn_hw` (no hyphens allowed) that repeats steps d and e, and enable it with `batocera-services`. Rewriting the overlay at each boot picks up a Batocera update's Saturn list.
   - g. Ask EmulationStation to reload (`/reloadgames`).
   - An uninstall script removes the overlay, the service, the links, this core's lines in `batocera.conf` and the folder.
   - Written 2026-12-05: see "Installer (written)" below.
6. **Tests** (below).

## Installer (written)

In the libretro tree, `tools/batocera/` (uncommitted; `.gitattributes` keeps it LF):

- `install.sh`: checks root, x86_64, Batocera 44 (`SATURN_HW_ANY_VERSION=1` skips this), the files against `SHA256SUMS`, the shape of the stock Saturn entry, and that nothing else is at the two `/usr` paths. Nothing is changed until they all pass. Then it copies the files to `/userdata/system/mednafen-saturn-hw/`, makes the links, loads the core once through its link (`python3` ctypes, `retro_api_version()`; this catches glibc or a `noexec` userdata), writes the overlay, installs and enables the service, and calls `/reloadgames`. Any failure after copying runs the uninstaller. No questions asked, so it also works piped from `curl` later.
- `uninstall.sh` (also copied to the install folder): removes our links only, disables and removes the service, removes the overlay, the `saturn...core=mednafen_saturn_hw` lines and `retroarchcore.beetle_saturn_vdp1_*` lines in `batocera.conf`, and the folder.
- `saturn-hw-ctl` (`link`, `unlink`, `overlay`, `loadtest`, `status`), `mednafen_saturn_hw.service`, `es_overlay.py` (the overlay: name + the stock `<emulators>` with `<core>mednafen_saturn_hw</core>` added to libretro; written only when it changes).
- `make_payload.sh [CORE_SO] [OUTDIR]`: makes `batocera-payload/saturn-hw/` (stripped core, `.info`, scripts, `SHA256SUMS`) and `saturn-hw.tar.gz`; strips CR. `batocera-payload/` is in `.gitignore`.
- `install_test.sh [CORE_SO]`: 39 checks against a fake Batocera 44 root (`SATURN_HW_ROOT`, fake `batocera-es-swissknife`, `batocera-services` and `curl`): install, reinstall, the service after a "reboot" and after the stock list changes, uninstall, `batocera.conf` cleanup, and refusals (Batocera 43, a foreign file at the core path, a damaged copy, a Saturn entry without libretro, a core that does not load, CRLF sources). All pass in WSL2 with a stub core and with the real core (2026-12-05). The CRLF check fails without the CR stripping.

First install on a box (built 2026-12-05 from `c787447` plus the uncommitted EGL crash fix; core SHA-256 `6949c663...`):

1. Copy `C:\Code\beetle-saturn-libretro\batocera-payload\saturn-hw` to `\\BATOCERA\share\` (that is `/userdata`).
2. In Batocera's xterm: `bash /userdata/saturn-hw/install.sh`.
3. Then the tests below; `bash /userdata/system/mednafen-saturn-hw/saturn-hw-ctl status` shows what is in place.

## Releases and updates (2026-12-10)

Each GitHub release on `rmccune83/beetle-saturn-libretro` carries three files: `saturn-hw.tar.gz`, `saturn-hw.version` and `saturn-hw-update`. The updater always reads `releases/latest/download/...`, so the tag name doesn't matter. The newest release that is not marked pre-release is the one the boxes get.

To publish a release:

1. Commit and push the libretro tree.
2. In WSL2: `cd /mnt/c/Code/beetle-saturn-libretro && sh tools/batocera/build_release.sh`. This takes about a minute and writes to `batocera-payload/`.
3. On GitHub, open Releases, then "Draft a new release". Make a new tag (for example `saturn-hw-2026.12.10`), attach the three files from `batocera-payload/`, and publish it as the latest release.

On the box:

- First install, from xterm: `curl -fsSL https://github.com/rmccune83/beetle-saturn-libretro/releases/latest/download/saturn-hw-update | bash`. The older way still works: copy the `saturn-hw` folder over and run `install.sh` from it.
- Updates: Ports, then "Beetle Saturn HW Update". Or from xterm: `bash /userdata/system/mednafen-saturn-hw/saturn-hw-update` (add `--check` to only check, `--force` to reinstall).
- The Ports entry needs at least one installed payload that includes it. A box installed from an older payload has no Ports entry until it is updated once from xterm.

## Plan B: custom Batocera image (fallback)

Copy the `libretro-beetle-saturn` package into a new package that builds `HAVE_VDP1_HWR=1` from the pushed commit. Add a core `.yml` with `systems: - saturn`, an entry point that maps `mednafen_saturn_hw` to the `BeetleSaturn` launcher, and build the image normally. This gives the native UI and launcher, and no writes to `/usr`. Costs: a full Batocera build, a reflash after each Batocera update, and a fork of Batocera's packages. Use it only if Plan A fails on v44.

## Box checks (read-only, on Batocera 44)

```
batocera-info
batocera-es-swissknife --version
ldd --version
ls -l /usr/lib/libretro | grep -i saturn
ls /usr/share/libretro/info | grep -i saturn
ls /usr/share/emulationstation/es_systems.cfg /etc/emulationstation/es_systems.cfg
touch /usr/lib/libretro/.write-test && rm /usr/lib/libretro/.write-test
ls /userdata/bios | grep -i -E 'sega_101|mpr-17933'
```

Also check:
- whether a harmless test overlay in `/userdata/system/configs/emulationstation/` is read on v44;
- what the stock Saturn `<emulators>` block lists, and whether it has a libretro entry to add to;
- whether the boot service recreates the links after a reboot;
- which directory RetroArch uses as its system folder (expected `/userdata/bios`, which is where the Saturn BIOS goes).

## Tests (on Batocera 44)

- The new core appears in the Saturn game's emulator/core options.
- Launching Sonic R: the RetroArch log names `mednafen_saturn_hw`, not `beetle-saturn`.
- Save state and load state work. Frames compared with the stock core match.
- `beetle_saturn_vdp1_renderer=opengl` takes effect at 2x. With EGL blocked, the core falls back to software at 1x.
- After a reboot the links and the overlay are still in place.
- The uninstaller removes the core, and stock Saturn still runs.
- Other emulators and systems are unaffected.

## Risks and unknowns

- **Silent fallback** to the stock core (see Findings). Every test checks the core name.
- **Generic launcher.** A core with a new name has no 3D pad, crosshair or wheel mapping in v1. Fixing it means registering the entry point, which is a `.dist-info` in Batocera's Python site-packages. That is another `/usr` write and is untested.
- **EGL.** The EGL path ran in WSL2 (Mesa llvmpipe and d3d12, log entry L2), not yet on Batocera's Mesa. The core needs GL 3.3 core profile.
- **glibc and libstdc++.** The core needs no libstdc++. The WSL2 build needs glibc 2.38 (2.34 without the C23 `strto*` names). Batocera 44 has 2.43, so this is settled; `ldd --version` on the box is the last check.
- **Batocera updates.** The stock `es_systems.cfg` location has moved between versions: the wiki says `/usr/share/emulationstation`, an old forum post says `/etc/emulationstation`. The installer must refuse unknown versions.
- **Sources.** The findings come from Batocera `master` and a 2022 wiki page, not from v44.
- **`curl | bash` runs remote code.** Pin a tag and check the SHA-256 in the one-liner.
- **BIOS.** The fork's `firmware/` directory holds BIOS images. No release may include them (already flagged in the handoff).

## Decisions pending

1. Core id `mednafen_saturn_hw` (proposed).
2. Plan A first, Plan B only if Plan A fails.
3. The first version uses the generic launcher.
4. The user installs WSL2 Ubuntu (`wsl --install Ubuntu`) for L2.
5. Publishing a GitHub release is outward-facing and needs approval first.
