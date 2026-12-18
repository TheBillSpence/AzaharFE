AzaharFE Native Builder for Windows x64
=======================================

1. Extract the whole ZIP on your PC. Keep the bin folder beside the app.
2. Run AzaharFE-Native-Builder.exe. Pick the AOT base IPA, then your own
   decrypted cartridge (.cci, .3ds or .cxi). Choose a new IPA filename.
3. Leave the window open while it compiles. It may need several GB of
   temporary space. Nothing is uploaded. Keep the finished IPA private.
4. Back up your saves before changing apps. Install the new IPA through
   your usual signing and installation process, including its Frameworks.
   Open the same cartridge inside AzaharFE. You still need the game file.

The base IPA alone has no game code. This build targets iOS 16 or later.
It automatically selects the packaged game by title, then checks the
executable. Bundled native code is on by default. Switch it off and reopen
to compare with your regular CPU settings. The older Snake Eater native
preview is separate and can stay off. A recovery launch skips native code.

Build 89 and later show "ARM64 library verified" after loading and
"Native ARM64 code ran" after the core reports native work. You can also
look for AOT27 status=ready and increasing native_ticks in diagnostics.
A v5 flight report with cpu=native means compiled code ran. An entry count
alone only shows that the builder found code. Neither counter measures FPS.

If you're using the base IPA by itself, it checks for debugger permission
once. With no debugger it starts FastInterp. Turn on Wait for StikDebug
in advanced settings only if you need time to attach after opening a game.
A matching native build skips the debugger check. Launching your chosen
game through the new IPA does not require changing your saved JIT preset.

If the title matches but code has changed or the library cannot load, this
session uses FastInterp. Other titles retain their usual CPU settings.
The builder targets the main executable. Relocated modules, uncovered code
and unsupported instructions use emulation. Azahar handles system calls,
graphics and sound. This experiment does not change any game's frame cap.

The builder reads a local cartridge you trust. It does not include a ROM,
game assets, keys, a decryption service or a signing service. Only install
your own output. The unsigned Windows tools and IPA are experimental.
The source is in TheBillSpence/AzaharFE on experiment/arm64-aot under
tools/ios-aot. See the included notices and source for component licenses.
