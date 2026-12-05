# Saturn GPU renderer: Batocera install plan (L5)

Status: research only, 2026-12-04. Nothing has been built, installed or changed in either repo. Read the handoff first: [ss-gpu-renderer-libretro-port.md](ss-gpu-renderer-libretro-port.md). This file is the plan for its step 3.

## Goal

Install the "Beetle Saturn HW" core (`mednafen_saturn_hw_libretro`) on Batocera v44, x86_64, with one `curl ... | bash` run from Batocera's xterm. The core must appear as an extra Saturn choice in the emulator/core options of a game. The stock core and every existing emulator stay as they are. The model is [batocera-switch](https://github.com/foclabroc/batocera-switch), which does the same for Switch emulators.

## Findings

Batocera v44 itself has not been checked on a box yet. The findings come from Batocera's `master` branch (as read on 2026-12-04), the batocera-switch repo, and the Batocera wiki. Each one needs confirming on a v44 box (see "Box checks").

- **Core files are looked up at fixed paths.** Batocera loads `/usr/lib/libretro/<core>_libretro.so` and requires `/usr/share/libretro/info/<core>_libretro.info`. Both must exist. Sources: [core.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/core.py), [libretro_info.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/libretro_info.py).
- **A missing core falls back silently.** If the chosen libretro core is not installed, Batocera logs a warning and runs its default core instead ([emulator.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/emulator.py), lines 154 to 162). A broken install looks like it works and runs stock Saturn. Every test must check which core actually ran.
- **The stock core is `beetle-saturn`.** Batocera builds it from `libretro/beetle-saturn-libretro` at a pinned commit and installs it as `/usr/lib/libretro/beetle-saturn_libretro.so` ([package files](https://github.com/batocera-linux/batocera.linux/tree/master/package/batocera/emulators/retroarch/libretro/libretro-beetle-saturn)). This corrects the earlier note that it ships `mednafen_saturn`.
- **The Saturn launcher is picked by core name.** Saturn-specific behaviour (3D pad type, light-gun crosshair, wheel) is a launcher class registered as an entry point under the core's name ([load.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/batocera_launch_libretro/load.py); [pyproject.toml](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-launch-libretro/pyproject.toml), line 19). A core with another name gets the generic class and loses that behaviour.
- **The Saturn emulator list is built into the image.** `es_systems.cfg` is generated at build time from package metadata ([es_systems.py](https://github.com/batocera-linux/batocera.linux/blob/master/python-src/batocera-es-system/batocera_es_system/es_systems.py)). A userdata install has to supply its own list.
- **Overlays.** EmulationStation reads `/userdata/system/configs/emulationstation/es_systems_<name>.cfg` as an overlay on the stock `es_systems.cfg` ([Batocera wiki](https://wiki.batocera.org/emulationstation:customize_systems)). The wiki says only changed fields are needed. It dates from 2022 and its version markers are placeholders. How `<emulators>` merges is unverified; copying the full stock Saturn block is safe either way.
- **batocera-switch, the pattern to copy.** [switch-install.sh](https://github.com/foclabroc/batocera-switch/blob/main/system/switch/extra/switch-install.sh) reads the Batocera major version and dispatches. For 42 to 44 it runs [newswitch.sh](https://github.com/foclabroc/toolbox/blob/main/app/newswitch.sh). That script writes [es_systems_switch.cfg](https://github.com/foclabroc/batocera-switch/blob/main/system/configs/emulationstation/es_systems_switch.cfg) under `/userdata/system/configs/emulationstation/`, creates `/userdata/system/services/custom_service`, runs `batocera-services enable custom_service`, and symlinks into `/usr/bin` at runtime. So runtime writes to `/usr` plus a boot service are a working pattern on 42+ for them. Their README requires EXT4 or BTRFS for userdata (symlinks). They bundle their own `xmlstarlet`, so Batocera may not have one.

## Plan A: curl install (proposed first)

1. **Box checks** (below) and the core id decision.
2. **Linux core build (L2).** Needs a WSL2 distribution; none was installed on 2026-12-04. Build with `make HAVE_VDP1_HWR=1`. Check the newest `GLIBC_` symbol (`objdump -T`) and the `libstdc++` dependency against Batocera's glibc. Run the EGL path. If EGL is unavailable the core must log "unavailable" and run in software at 1x.
3. **Core id `mednafen_saturn_hw`.** The Makefile already produces `mednafen_saturn_hw_libretro.so` and `mednafen_saturn_hw_libretro.info`, which match Batocera's lookup. The stock `beetle-saturn` is untouched.
4. **Release.** A GitHub release on the beetle-saturn-libretro repo, from a tag, with the `.so`, the `.info` and SHA-256 sums. `origin/master` is `c787447` on 2026-12-04; the tag should point at a commit that is pushed.
5. **Installer** (bash, same shape as switch-install):
   - a. Refuse unless the box is Batocera 44 on x86_64 (`batocera-info`, `batocera-es-swissknife --version`).
   - b. Download the release and check the SHA-256. No BIOS in the payload.
   - c. Install the files under `/userdata/system/mednafen-saturn-hw/`.
   - d. Link `/usr/lib/libretro/mednafen_saturn_hw_libretro.so` and `/usr/share/libretro/info/mednafen_saturn_hw_libretro.info` to those copies.
   - e. Write `/userdata/system/configs/emulationstation/es_systems_saturn_hw.cfg`. Take the Saturn `<system>` block from the stock `es_systems.cfg`, found by path rather than hard-coded, and add `<core>mednafen_saturn_hw</core>` to the libretro emulator's cores. Leave out `<command>` and change no defaults. Use `python3` for the XML.
   - f. Add a boot service at `/userdata/system/services/mednafen-saturn-hw` that repeats step d, and enable it with `batocera-services`.
   - g. Restart EmulationStation.
   - An uninstall script removes the overlay, the service, the links and the folder.
6. **Tests** (below).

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
- **EGL.** The EGL path has never run, on Linux or on Batocera's Mesa. The core needs GL 3.3 core profile.
- **glibc and libstdc++.** Unknown until the box checks.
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
