#import "AZOptions.h"

NSArray<NSString *> *AZOptionKeys(void) {
    return @[@"AzaharGameTuning", @"AzaharCompactStartup", @"AzaharJITPreset", @"AzaharExperimentalJIT", @"AzaharJITSpeed", @"AzaharShaderJIT", @"AzaharWaitForJIT", @"AzaharDeepProfile",
             @"AzaharSoftwareThreads", @"AzaharSoftwareRasterizer", @"citra_graphics_api", @"citra_resolution_factor",
             @"citra_layout_option", @"citra_swap_screen", @"citra_use_disk_shader_cache",
             @"AzaharShaderPrecompile", @"AzaharRebuildInterruptedCache",
             @"AzaharAsyncShaders", @"AzaharVulkanShaderOptimize", @"AzaharHalfRGB", @"AzaharChannelReuse",
             @"AzaharFrameCompiler", @"AzaharNativeLeaves", @"AzaharAOT", @"AzaharNativeMode", @"AzaharNativePreview", @"AzaharFrameReuse",
             @"AzaharVulkanReadback", @"AzaharPresentation",
             @"AzaharLandscapeLayout", @"AzaharTouchSize", @"AzaharDisplayAspect", @"AzaharHideControls", @"AzaharControlOpacity"];
}
NSString *AZOptionTitle(NSString *key) {
    return @{@"AzaharGameTuning":@"Game performance profiles",
             @"AzaharCompactStartup":@"Low-memory startup",
             @"AzaharJITPreset":@"JIT", @"AzaharExperimentalJIT":@"CPU JIT", @"AzaharJITSpeed":@"JIT performance mode",
             @"AzaharWaitForJIT":@"Wait for StikDebug",
             @"AzaharDeepProfile":@"Detailed CPU/GPU profiling",
             @"AzaharShaderJIT":@"Native shader JIT (CPU paths)",
             @"AzaharSoftwareThreads":@"Software graphics threads",
             @"AzaharSoftwareRasterizer":@"Software rasterizer",
             @"citra_graphics_api":@"Graphics API",
             @"citra_resolution_factor":@"Output resolution",
             @"citra_layout_option":@"Screen layout",
             @"citra_swap_screen":@"Primary screen",
             @"citra_use_disk_shader_cache":@"Shader disk cache",
             @"AzaharShaderPrecompile":@"Shader precompilation",
             @"AzaharRebuildInterruptedCache":@"Rebuild interrupted shader cache",
             @"AzaharAsyncShaders":@"Async shader compilation",
             @"AzaharVulkanShaderOptimize":@"Vulkan GPU shader specialization",
             @"AzaharHalfRGB":@"Half-precision color (experimental)",
             @"AzaharChannelReuse":@"Vulkan channel reuse",
             @"AzaharFrameCompiler":@"Frame compilation",
             @"AzaharNativeLeaves":@"Native game functions",
             @"AzaharNativeMode":@"Native runtime",
             @"AzaharAOT":@"Bundled native code",
             @"AzaharNativePreview":@"Native routine scan (test)",
             @"AzaharFrameReuse":@"Cross-frame reuse",
             @"AzaharVulkanReadback":@"Vulkan framebuffer readback",
             @"AzaharPresentation":@"Vulkan presentation", @"AzaharLandscapeLayout":@"Landscape layout",
             @"AzaharTouchSize":@"Touchscreen size", @"AzaharDisplayAspect":@"Display aspect ratio",
             @"AzaharHideControls":@"Hide controls with controller", @"AzaharControlOpacity":@"Control opacity"}[key];
}
NSArray<NSString *> *AZChoices(NSString *key) {
    if ([key isEqual:@"AzaharNativeMode"]) return @[@"auto", @"metal_native", @"smooth", @"compat"];
    if ([key isEqual:@"AzaharAOT"] || [key isEqual:@"AzaharGameTuning"] || [key isEqual:@"AzaharCompactStartup"]) return @[@"on", @"off"];
    if ([key isEqual:@"AzaharJITPreset"]) return @[@"combined", @"off", @"custom"];
    if ([key isEqual:@"AzaharExperimentalJIT"] || [key isEqual:@"AzaharWaitForJIT"]) return @[@"off", @"on"];
    // The first value preserves the speed default for legacy manual configurations.
    if ([key isEqual:@"AzaharJITSpeed"]) return @[@"fast", @"fastmem", @"fastmemfp", @"hyper", @"hyperfp", @"turbo", @"direct", @"linked", @"safe"];
    if ([key isEqual:@"AzaharShaderJIT"] || [key isEqual:@"AzaharDeepProfile"] || [key isEqual:@"AzaharAsyncShaders"] || [key isEqual:@"AzaharRebuildInterruptedCache"]) return @[@"off", @"on"];
    if ([key isEqual:@"citra_use_disk_shader_cache"]) return @[@"enabled", @"disabled"];
    if ([key isEqual:@"AzaharHalfRGB"] || [key isEqual:@"AzaharChannelReuse"] || [key isEqual:@"AzaharNativePreview"] ||
        [key isEqual:@"AzaharFrameReuse"]) return @[@"off", @"on"];
    // AZValue only uses the first choice when neither scope has a valid preference.
    if ([key isEqual:@"AzaharShaderPrecompile"] || [key isEqual:@"AzaharFrameCompiler"] ||
        [key isEqual:@"AzaharNativeLeaves"] || [key isEqual:@"AzaharVulkanShaderOptimize"])
        return @[@"on", @"off"];
    if ([key isEqual:@"AzaharPresentation"]) return @[@"metal_split", @"metal", @"metal_sync", @"readback"];
    if ([key isEqual:@"AzaharLandscapeLayout"]) return @[@"corner", @"stacked", @"top_only"];
    if ([key isEqual:@"AzaharTouchSize"]) return @[@"30", @"15", @"20", @"25", @"35", @"40", @"45", @"50", @"55", @"60"];
    if ([key isEqual:@"AzaharDisplayAspect"]) return @[@"native", @"stretch"];
    if ([key isEqual:@"AzaharHideControls"]) return @[@"on", @"off"];
    if ([key isEqual:@"AzaharControlOpacity"]) return @[@"45", @"20", @"30", @"60", @"80", @"100"];
    if ([key isEqual:@"AzaharVulkanReadback"]) return @[@"async", @"sync"];
    if ([key isEqual:@"AzaharSoftwareThreads"]) return @[@"auto", @"1", @"2", @"4", @"6"];
    if ([key isEqual:@"AzaharSoftwareRasterizer"]) return @[@"optimized", @"reference"];
    // Safe default, per-game overrides require explicit experimental opt-in.
    if ([key isEqual:@"citra_graphics_api"]) return @[@"Vulkan", @"Software"];
    if ([key isEqual:@"citra_resolution_factor"]) return @[@"1", @"2", @"3", @"4"];
    if ([key isEqual:@"citra_layout_option"]) return @[@"default", @"single_screen", @"large_screen", @"side_by_side"];
    return @[@"Top", @"Bottom"];
}
NSString *AZChoiceTitle(NSString *key, NSString *v) {
    if ([key isEqual:@"AzaharNativeMode"])
        return @{@"auto":@"Automatic", @"metal_native":@"Native Metal (test)",
                 @"smooth":@"Native Metal + smoothing (test)", @"compat":@"Compatibility"}[v] ?: v;
    if ([key isEqual:@"AzaharJITPreset"] && [v isEqual:@"off"])
        return @"FastInterp (no JIT)";
    if ([key isEqual:@"AzaharExperimentalJIT"] && [v isEqual:@"off"])
        return @"Off (FastInterp)";
    if ([key isEqual:@"AzaharSoftwareThreads"] && ![v isEqual:@"auto"])
        return [NSString stringWithFormat:@"%@ threads", v];
    if ([key isEqual:@"AzaharTouchSize"] || [key isEqual:@"AzaharControlOpacity"])
        return [NSString stringWithFormat:@"%@%%",v];
    return @{@"metal":@"Async Metal (combined, experimental)", @"metal_split":@"Async Metal (split, default)", @"metal_sync":@"Direct Metal (synchronous)", @"readback":@"CPU readback (compatibility)",
             @"corner":@"Option B — Corner (default)", @"stacked":@"Option A — Stacked",
             @"top_only":@"Top screen only", @"native":@"Original (no stretch)", @"stretch":@"Stretch to fit",
             @"combined":@"Automatic (recommended)", @"custom":@"Advanced settings",
             @"on":@"On", @"off":@"Off", @"enabled":@"Enabled", @"disabled":@"Disabled",
             @"safe":@"Compatibility (fallback)", @"linked":@"Linked blocks (test)",
             @"fast":@"Fast dispatch", @"fastmem":@"Guarded Fastmem",
             @"fastmemfp":@"Guarded Fastmem + relaxed FP", @"hyper":@"Hyper JIT (page table)",
             @"hyperfp":@"Hyper JIT + relaxed FP (highest risk)", @"turbo":@"Turbo JIT (experimental)",
             @"direct":@"Turbo + Direct RAM (high risk)",
             @"async":@"Pipelined (3 buffers)", @"sync":@"Synchronous (compatibility)",
             @"auto":@"Automatic", @"Software":@"Software (compatibility)",
             @"optimized":@"Optimized tiles + NEON", @"reference":@"Reference (previous path)",
             @"Vulkan":@"Vulkan via MoltenVK (default)",
             @"1":@"1× Native (400×240)", @"2":@"2× (800×480)",
             @"3":@"3× (1200×720)", @"4":@"4× (1600×960)",
             @"default":@"Top and bottom", @"single_screen":@"Single screen",
             @"large_screen":@"Large and small", @"side_by_side":@"Side by side"}[v] ?: v;
}
static NSString *GameKey(NSURL *game) {
    return [@"AZGameOptions/" stringByAppendingString:game.lastPathComponent];
}
BOOL AZHasOverride(NSString *key, NSURL *game) {
    return [AZChoices(key) containsObject:[NSUserDefaults.standardUserDefaults dictionaryForKey:GameKey(game)][key] ?: @""];
}
NSString *AZValue(NSString *key, NSURL *game) {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if (game && AZHasOverride(key, game)) return [defaults dictionaryForKey:GameKey(game)][key];
    if ([key isEqual:@"AzaharJITPreset"]) {
        // Existing per-game tuning still takes precedence over the universal preset.
        if (game && (AZHasOverride(@"AzaharExperimentalJIT", game) ||
                     AZHasOverride(@"AzaharJITSpeed", game) || AZHasOverride(@"AzaharShaderJIT", game))) return @"custom";
        NSString *saved = [defaults stringForKey:key];
        if ([AZChoices(key) containsObject:saved ?: @""]) return saved;
        if ([defaults objectForKey:@"AzaharExperimentalJIT"] || [defaults objectForKey:@"AzaharJITSpeed"])
            return @"custom";
        return @"combined";
    }
    if ([key isEqual:@"AzaharExperimentalJIT"]) return [defaults boolForKey:key] ? @"on" : @"off";
    NSString *value = [defaults stringForKey:key];
    return [AZChoices(key) containsObject:value ?: @""] ? value : AZChoices(key).firstObject;
}
NSDictionary<NSString *, NSString *> *AZLaunchOptions(NSURL *game) {
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    for (NSString *key in AZOptionKeys()) values[key] = AZValue(key, game);
    NSString *preset = values[@"AzaharJITPreset"];
    if ([preset isEqual:@"combined"]) {
        values[@"AzaharExperimentalJIT"] = @"on";
        values[@"AzaharJITSpeed"] = @"fastmem";
        values[@"AzaharShaderJIT"] = @"on";
    } else if ([preset isEqual:@"off"]) {
        values[@"AzaharExperimentalJIT"] = @"off";
        values[@"AzaharShaderJIT"] = @"off";
    } else if (game && (AZHasOverride(@"AzaharJITPreset", game) ||
                        [NSUserDefaults.standardUserDefaults objectForKey:@"AzaharJITPreset"])) {
        NSString *universal = AZValue(@"AzaharJITPreset", nil);
        if (!AZHasOverride(@"AzaharExperimentalJIT", game) && ![universal isEqual:@"custom"])
            values[@"AzaharExperimentalJIT"] = [universal isEqual:@"combined"] ? @"on" : @"off";
        if (!AZHasOverride(@"AzaharJITSpeed", game) && [universal isEqual:@"combined"])
            values[@"AzaharJITSpeed"] = @"fastmem";
        if (!AZHasOverride(@"AzaharShaderJIT", game) && ![universal isEqual:@"custom"])
            values[@"AzaharShaderJIT"] = [universal isEqual:@"combined"] ? @"on" : @"off";
    }
    if (![values[@"AzaharExperimentalJIT"] isEqual:@"on"]) values[@"AzaharShaderJIT"] = @"off";
    return [values copy];
}
// Session-only overrides. Never write them back to game or universal preferences.
NSDictionary<NSString *, NSString *> *AZRecoveryOptions(
    NSDictionary<NSString *, NSString *> *options, NSString *stage) {
    if (![options[@"AzaharCompactStartup"] isEqual:@"on"] ||
        ![@[@"opening", @"jit", @"core", @"vulkan", @"first-frame", @"playing"]
            containsObject:stage ?: @""]) return options;
    NSMutableDictionary *values = [options mutableCopy];
    values[@"AzaharNativeMode"] = @"compat";
    values[@"citra_resolution_factor"] = @"1";
    if ([@[@"vulkan", @"first-frame", @"playing"] containsObject:stage] &&
        [@[@"metal_split", @"metal"] containsObject:options[@"AzaharPresentation"] ?: @""])
        values[@"AzaharPresentation"] = @"metal_sync";
    for (NSString *key in @[@"AzaharGameTuning", @"AzaharShaderPrecompile", @"AzaharRebuildInterruptedCache",
                            @"AzaharChannelReuse", @"AzaharFrameCompiler", @"AzaharFrameReuse",
                            @"AzaharNativeLeaves", @"AzaharAOT", @"AzaharNativePreview", @"AzaharWaitForJIT", @"AzaharDeepProfile", @"AzaharAsyncShaders",
                            @"AzaharVulkanShaderOptimize", @"AzaharHalfRGB"]) values[key] = @"off";
    if ([stage isEqual:@"vulkan"]) values[@"citra_use_disk_shader_cache"] = @"disabled";
    if ([stage isEqual:@"jit"]) {
        values[@"AzaharJITPreset"] = @"off";
        values[@"AzaharExperimentalJIT"] = @"off";
        values[@"AzaharShaderJIT"] = @"off";
    }
    return [values copy];
}
NSArray<NSString *> *AZDisplayKeys(void) {
    return @[@"AzaharLandscapeLayout", @"AzaharTouchSize", @"AzaharDisplayAspect",
             @"AzaharHideControls", @"AzaharControlOpacity"];
}
BOOL AZLaunchOptionsRequireRestart(NSDictionary<NSString *, NSString *> *before,
                                   NSDictionary<NSString *, NSString *> *after) {
    for (NSString *key in AZOptionKeys()) {
        if ([key isEqual:@"AzaharJITPreset"] || [AZDisplayKeys() containsObject:key]) continue;
        if ([key isEqual:@"AzaharJITSpeed"] &&
            [before[@"AzaharExperimentalJIT"] isEqual:@"off"] &&
            [after[@"AzaharExperimentalJIT"] isEqual:@"off"]) continue;
        if (![before[key] isEqual:after[key]]) return YES;
    }
    return NO;
}
void AZSetValue(NSString *key, NSString *value, NSURL *game) {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if (game) {
        NSMutableDictionary *values = [[defaults dictionaryForKey:GameKey(game)] mutableCopy] ?: [NSMutableDictionary new];
        values[key] = value;
        if (!value && [key isEqual:@"AzaharJITPreset"]) {
            [values removeObjectForKey:@"AzaharExperimentalJIT"];
            [values removeObjectForKey:@"AzaharJITSpeed"];
            [values removeObjectForKey:@"AzaharShaderJIT"];
        }
        if (values.count) [defaults setObject:values forKey:GameKey(game)];
        else [defaults removeObjectForKey:GameKey(game)];
    } else if ([key isEqual:@"AzaharExperimentalJIT"]) {
        [defaults setBool:[value isEqual:@"on"] forKey:key];
    } else {
        [defaults setObject:value forKey:key];
    }
}
void AZResetGameOptions(NSURL *game) {
    [NSUserDefaults.standardUserDefaults removeObjectForKey:GameKey(game)];
}

// Factory defaults for just this title. Do not let existing universal
// preferences silently override this explicit selection.
void AZRestoreGameDefaults(NSURL *game) {
    if (!game) return;
    NSMutableDictionary *defaults = [NSMutableDictionary dictionary];
    for (NSString *key in AZOptionKeys()) defaults[key] = AZChoices(key).firstObject;
    defaults[@"AzaharJITPreset"] = @"combined";
    defaults[@"AzaharExperimentalJIT"] = @"on";
    defaults[@"AzaharJITSpeed"] = @"fastmem";
    defaults[@"AzaharShaderJIT"] = @"on";
    [NSUserDefaults.standardUserDefaults setObject:defaults forKey:GameKey(game)];
}
