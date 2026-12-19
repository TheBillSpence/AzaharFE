AzaharFE Native Builder for Windows x64
======================================

Quick update from your personal native IPA

1. Extract this ZIP into a new folder.
2. Drop your own previously built AzaharFE-Native.ipa onto
   AzaharFE-Native-Builder.exe. Only use an IPA you built and trust.
3. Save the updated IPA with a new name. Back up your saves and sign and
   install it as usual. Open the same game in AzaharFE.

This copies only the native library and title into the new base. It works
offline and skips recompiling. Your original IPA is unchanged. Rebuilding
from the cartridge is required to add new targets from a log.

First build

1. Extract the whole ZIP to a folder on your PC. Leave the base IPA, the
   bin folder and AzaharFE-Native-Builder.exe together.
2. Open AzaharFE-Native-Builder.exe and choose your own decrypted cartridge
   (.cci, .3ds or .cxi). You can also drop the game onto the EXE.
3. Pick a new filename such as Snake-Eater-Native.ipa. The compiler needs
   temporary disk space and may take a while on older PCs. Leave it open.
4. Back up your saves. Sign and install the new personal IPA in your usual
   way. The signing tool needs to include the libraries in Frameworks.
   Open the same cartridge in AzaharFE. The game file is still required.

If there is no base IPA in the folder, the app asks you to select one.
The base alone runs the emulator without a bundled game. A personal IPA
contains compiled game code. Keep it private. No files are uploaded.

Check the result

Look for "Native ARM64 code ran" in the app or cpu=native on the v5
flight report. "ARM64 library verified" means it loaded. Increasing
native_ticks in AOT27 diagnostics confirms execution. These are emulated
timing units. Check the Performance lines separately to compare FPS.

Optional local profile

If AzaharFE-Hints.txt is beside the builder, opening the EXE and selecting
the game automatically checks that profile. The builder uses only targets
matching the exact game and executable. You can move the text file out of
the folder to disable it, or select your own log to override it. A profile
does not include the cartridge. Keep your personal kit private.

Optional second build for the same game

1. Play through a slow section in a personal IPA made with build 90 or
   later. Stop the game normally. Save AzaharJITDiagnostics.txt before
   playing a different game. Do not use a .bin flight file for this step.
2. Copy that text file to Windows. Drop the log on the EXE and choose
   the same game when asked. You can also select both files together.
3. Save the result under a new name. The builder only uses hints from
   the matching title and executable. Its final message reports how many
   logged addresses are in the new entry table. If no targets match,
   there is no reason to reinstall for this pass.
4. Compare the same save, scene and resolution. More native targets do
   not guarantee higher FPS. A repeatable result matters more than a peak.

Troubleshooting

Bundled native code is on by default. Turn it off and reopen the game
to compare against regular emulation. The separate Snake Eater native
preview can stay off. A recovery launch skips bundled code for that run.

Matching native launches skip the StikDebug check. The ordinary CPU path
checks permission once unless Wait for StikDebug is enabled. Other games
keep their own settings. Changed executable code or a failed library load
can cause a matching game to run in FastInterp for that session.

The target is iOS 16 or later. This experimental build recompiles the main
CPU executable. Azahar handles graphics, sound and system calls. Dynamic
modules and unsupported instructions use emulation. No game's frame limit
is changed. The unsigned tools include no game, firmware or keys.
Use your own trusted dump and keep generated IPAs private.

Source is under tools/ios-aot in TheBillSpence/AzaharFE on the
experiment/arm64-aot branch. License notices are included.
