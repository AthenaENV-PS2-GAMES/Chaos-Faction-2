# Chaos Faction 2 — PS2

A native PlayStation 2 port of Chaos Faction 2 built with AthenaENV. This repository contains the playable release.

## How to play

- **PS2 with OPL.** Copy the ISO to the `DVD/` folder on the drive used by OPL. For cover art and screenshots, copy the artwork files to the `ART/` folder on the same drive. Select **Chaos Faction 2** from the game list. [ISO file](dist/BREW_000.04.Chaos%20Faction%202.iso) · [OPL artwork](dist/ART/)
- **PS2 with wLaunchELF.** Copy `cf2.elf`, `athena.ini`, and the `assets/` folder to the same directory on your storage device. Launch `cf2.elf` from wLaunchELF.
- **PCSX2.** Open the ISO directly in the emulator.

In menus, use the D-pad to navigate, Cross to confirm, and Circle to go back. Press START to pause a match or skip the intro. In the editor, the right analog stick moves the cursor.

### Local multiplayer

Deathmatch supports up to four local players over a PS2 Multitap. Connect the controllers before starting the match and enable the corresponding player slots on the player selection screen. A connected controller takes over its enabled slot. P3 and P4 remain CPU opponents when their slots are enabled without a matching controller. Player 1 controls the menus.

## Source code

- [`native/app/`](native/app/) contains the C game runtime, including input, audio, saving, and the generated C game logic in [`native/app/gen/`](native/app/gen/).
- [`native/flashstage/`](native/flashstage/) contains the renderer and its AthenaENV module definition.

To build, use a clean AthenaENV checkout at commit `4b28bfd920907b64d2491f4d98311d1db19ff75b` with the PS2 toolchain configured. Set `ATHENA_CHECKOUT` to that directory, then run these commands from the port directory.

```sh
cp -R native/app "$ATHENA_CHECKOUT/src/cf2app"
cp -R native/flashstage "$ATHENA_CHECKOUT/src/modules/flashstage"
cd "$ATHENA_CHECKOUT"
node tools/modules.js configure --modules=flashstage,archive,loop,cdrom,color,draw,font,gamepad,image,iop,memcard,screen,sound,system,timer,usbmass,video
app_sources=$(find src/cf2app -name '*.c' | sort | paste -sd ' ' -)
make RUNTIME=native EE_BIN_PREF=cf2 "APP_SRCS=$app_sources"
```

The build produces `bin/cf2.elf`.

## Credits

Original game by Dissolute Productions, sponsored by Armor Games. AthenaENV runtime by Daniel Santos and contributors. [Notices](NOTICE) · [AthenaENV license](LICENSE.Athena.txt)
