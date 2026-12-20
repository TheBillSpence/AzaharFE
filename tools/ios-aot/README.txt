AzaharFE Native Builder for Windows x64
======================================

Build one private IPA for several games

1. Extract the entire kit on Windows. Keep the supplied clean base, bin
   folder and AzaharFE-Native-Builder.exe together.
2. To keep Snake Eater, select your own Snake Eater native IPA together
   with the new decrypted .cci, .3ds or .cxi files. Drag the whole
   selection onto AzaharFE-Native-Builder.exe. You can also start fresh
   with just the cartridges. Choose one revision per title, up to ten
   titles in all. A previous personal IPA can contain several libraries.
3. Choose a NEW output filename. Games compile one at a time. Leave
   enough free disk space for the ARM64 libraries, the largest temporary
   project and the final IPA. Your original files stay unchanged.
4. Back up saves. Sign the resulting IPA including every dylib in
   Frameworks and install it as usual. Open the matching games from
   your library. You still need the cartridges. Keep this IPA private.

For Build 96, keep AzaharFE-96-AOT-Base.ipa in the extracted folder.
For example, drop AzaharFE-96-Snake-Eater-Native.ipa and your decrypted
Revelations cartridge onto the builder together. Save the new IPA
under a different name. You can add the other eight games the same way.

To add another game later, drop your most recent personal IPA together
with the new game. To replace a revision, rebuild from the cartridges
without the old IPA. Repeated title IDs are rejected. Only import your
own trusted IPAs. The builder copies their native libraries, never their
old emulator or app resources. The emulator selects the library by
program ID and verifies the loaded executable before running code.

On the phone

With Game performance profiles enabled and split async Metal selected,
choose Native Metal or Native Metal + smoothing under Native runtime
for the ten supported profiles. Both are tests. They can run without
a bundled game library. Smoothing blends images and may add latency.
Native routine scan is an optional local test when no library matches.

When CPU JIT is on, turning off Wait for StikDebug skips the startup
delay. If permission arrives later, the app can switch from FastInterp
to CPU JIT. Look for JIT is active or guestJIT=1 in Flight v8. Connect
before launch for shader JIT. A matching library takes priority. Turn
off Bundled native code for that game if you want to test CPU JIT.

Profiles cover Snake Eater 3D, Resident Evil Revelations, Monster Hunter
4 Ultimate, Monster Hunter Generations, Xenoblade Chronicles 3D, Hyrule
Warriors Legends, Luigi's Mansion Dark Moon, Super Smash Bros. for
Nintendo 3DS, Kid Icarus Uprising and Pokemon Ultra Sun.

Quick update from your personal native IPA

1. Extract this ZIP into a new folder.
2. Drop your own previously built AzaharFE-Native.ipa onto
   AzaharFE-Native-Builder.exe. Only use an IPA you built and trust.
3. Save the updated IPA with a new name. Back up your saves and sign and
   install it as usual. Open the same game in AzaharFE.

This copies only the native libraries and any title tag into the new base. It works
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

Look for "Native ARM64 code ran" in the app or cpu=native on the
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
to compare against regular emulation. The native routine scan can stay off. A recovery launch skips bundled code for that run.

Matching libraries take priority over JIT. To test CPU JIT instead,
turn off Bundled native code for that title and enable CPU JIT. With
Wait for StikDebug off, the app starts immediately and checks again
during play. With it on, the app allows 15 seconds up front. A late
connection can enable CPU JIT. Connect before launch for shader JIT.
Check guestJIT in Flight v8 for confirmed execution. Changed executable code or a failed library load
can cause a matching game to run in FastInterp for that session.

The target is iOS 16 or later. This experimental build recompiles the main
CPU executable. Azahar handles graphics, sound and system calls. Dynamic
modules and unsupported instructions use emulation. No game's frame limit
is changed. The unsigned tools include no game, firmware or keys.
Use your own trusted dump and keep generated IPAs private.

Source is under tools/ios-aot in TheBillSpence/AzaharFE on the
experiment/arm64-aot branch. License notices are included.
