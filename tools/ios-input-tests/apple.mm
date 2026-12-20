#import "AZOptions.h"
#include "AZControllerInput.h"
#include "AZDisplayGeometry.h"
#include "AZDeckLayout.h"
#include "metal_progress.h"
#include <cassert>

int main() {
    TestMetalProgress();
    @autoreleasepool {
        NSURL *game = [NSURL fileURLWithPath:@"/Ocarina.3ds"];
        AZResetGameOptions(game);
        NSURL *other = [NSURL fileURLWithPath:@"/Other.3ds"];
        AZSetValue(@"AzaharPresentation", @"readback", nil);
        AZSetValue(@"AzaharPresentation", @"metal_sync", other);
        AZSetValue(@"citra_resolution_factor", @"4", game);
        AZSetValue(@"AzaharJITPreset", @"off", game);
        AZRestoreGameDefaults(game);
        NSDictionary *factory = AZLaunchOptions(game);
        assert([factory[@"citra_resolution_factor"] isEqual:@"1"]);
        assert([factory[@"AzaharPresentation"] isEqual:@"metal_split"]);
        assert([factory[@"citra_graphics_api"] isEqual:@"Vulkan"]);
        for (NSString *key in @[@"AzaharExperimentalJIT", @"AzaharShaderJIT", @"AzaharGameTuning",
                    @"AzaharCompactStartup", @"AzaharShaderPrecompile", @"AzaharNativeLeaves",
                    @"AzaharFrameCompiler", @"AzaharVulkanShaderOptimize", @"AzaharAOT"])
            assert([factory[key] isEqual:@"on"]);
        assert([AZLaunchOptions(other)[@"AzaharPresentation"] isEqual:@"metal_sync"]);
        assert([AZLaunchOptions(nil)[@"AzaharPresentation"] isEqual:@"readback"]);
        AZResetGameOptions(game);
        assert([AZLaunchOptions(game)[@"AzaharPresentation"] isEqual:@"readback"]);
        AZResetGameOptions(other);
        AZSetValue(@"AzaharPresentation", nil, nil);
        AZSetValue(@"AzaharNativeMode", nil, nil);
        assert([AZLaunchOptions(game)[@"AzaharNativeMode"] isEqual:@"auto"]);
        AZSetValue(@"AzaharNativeMode", @"smooth", game);
        assert([AZLaunchOptions(game)[@"AzaharNativeMode"] isEqual:@"smooth"]);
        assert([AZLaunchOptions(nil)[@"AzaharNativeMode"] isEqual:@"auto"]);
        AZSetValue(@"AzaharNativeMode", nil, game);
        [NSUserDefaults.standardUserDefaults removeObjectForKey:@"AzaharPresentation"];
        for (NSString *key in @[@"AzaharFrameCompiler", @"AzaharNativeLeaves", @"AzaharVulkanShaderOptimize"]) {
            AZSetValue(key, nil, nil);
            NSDictionary *base = AZLaunchOptions(game);
            assert([base[key] isEqual:@"on"]);
            AZSetValue(key, @"off", nil);
            assert([AZLaunchOptions(game)[key] isEqual:@"off"]);
            assert(AZLaunchOptionsRequireRestart(base, AZLaunchOptions(game)));
            AZSetValue(key, @"on", game);
            assert([AZLaunchOptions(game)[key] isEqual:@"on"]);
            assert([AZLaunchOptions(nil)[key] isEqual:@"off"]);
            AZSetValue(key, nil, game);
            AZSetValue(key, nil, nil);
        }
        [NSUserDefaults.standardUserDefaults removeObjectForKey:@"citra_graphics_api"];
        assert([AZLaunchOptions(game)[@"citra_graphics_api"] isEqual:@"Vulkan"]);
        AZSetValue(@"citra_graphics_api", @"Software", nil);
        assert([AZLaunchOptions(game)[@"citra_graphics_api"] isEqual:@"Software"]);
        [NSUserDefaults.standardUserDefaults removeObjectForKey:@"citra_graphics_api"];
        for (NSString *key in @[@"AzaharGameTuning", @"AzaharCompactStartup", @"AzaharAOT"]) {
            assert([AZLaunchOptions(game)[key] isEqual:@"on"]);
            NSDictionary *base = AZLaunchOptions(game);
            AZSetValue(key, @"off", game);
            assert([AZLaunchOptions(game)[key] isEqual:@"off"]);
            assert([AZLaunchOptions(nil)[key] isEqual:@"on"]);
            assert(AZLaunchOptionsRequireRestart(base, AZLaunchOptions(game)));
            AZSetValue(key, nil, game);
        }
        NSMutableDictionary *normal = [AZLaunchOptions(game) mutableCopy];
        normal[@"citra_resolution_factor"] = @"4";
        normal[@"AzaharFrameCompiler"] = @"on";
        normal[@"AzaharHalfRGB"] = @"on";
        normal[@"AzaharNativePreview"] = @"on";
        assert([normal[@"AzaharWaitForJIT"] isEqual:@"off"]);
        assert(AZRecoveryOptions(normal, @"permission") == normal);
        normal[@"AzaharWaitForJIT"] = @"on";
        assert(AZRecoveryOptions(normal, nil) == normal);
        assert(AZRecoveryOptions(normal, @"unknown") == normal);
        NSDictionary *retry = AZRecoveryOptions(normal, @"vulkan");
        assert([retry[@"citra_resolution_factor"] isEqual:@"1"]);
        assert([retry[@"citra_use_disk_shader_cache"] isEqual:@"disabled"]);
        assert([retry[@"AzaharExperimentalJIT"] isEqual:@"on"]);
        assert([retry[@"AzaharShaderPrecompile"] isEqual:@"off"]);
        assert([retry[@"AzaharFrameCompiler"] isEqual:@"off"]);
        assert([retry[@"AzaharHalfRGB"] isEqual:@"off"]);
        assert([retry[@"AzaharNativePreview"] isEqual:@"off"]);
        assert([retry[@"AzaharAOT"] isEqual:@"off"]);
        assert([retry[@"AzaharNativeMode"] isEqual:@"compat"]);
        assert([retry[@"AzaharWaitForJIT"] isEqual:@"off"]);
        assert([normal[@"citra_resolution_factor"] isEqual:@"4"]);
        assert([normal[@"AzaharFrameCompiler"] isEqual:@"on"]);
        retry = AZRecoveryOptions(normal, @"jit");
        assert([retry[@"AzaharExperimentalJIT"] isEqual:@"off"]);
        assert([retry[@"AzaharShaderJIT"] isEqual:@"off"]);
        assert([retry[@"citra_use_disk_shader_cache"] isEqual:@"enabled"]);
        normal[@"AzaharCompactStartup"] = @"off";
        assert(AZRecoveryOptions(normal, @"jit") == normal);
        assert([AZLaunchOptions(game)[@"AzaharJITPreset"] isEqual:@"combined"]);
        assert([AZLaunchOptions(game)[@"AzaharJITSpeed"] isEqual:@"fastmem"]);
        assert([AZLaunchOptions(game)[@"AzaharShaderJIT"] isEqual:@"on"]);
        assert([AZChoices(@"AzaharJITSpeed") containsObject:@"hyperfp"]);
        assert([AZLaunchOptions(game)[@"citra_use_disk_shader_cache"] isEqual:@"enabled"]);
        [NSUserDefaults.standardUserDefaults removeObjectForKey:@"AzaharShaderPrecompile"];
        assert([AZLaunchOptions(game)[@"AzaharShaderPrecompile"] isEqual:@"on"]);
        AZSetValue(@"AzaharShaderPrecompile", @"off", game);
        assert([AZLaunchOptions(game)[@"AzaharShaderPrecompile"] isEqual:@"off"]);
        assert([AZLaunchOptions(game)[@"citra_use_disk_shader_cache"] isEqual:@"enabled"]);
        AZSetValue(@"AzaharShaderPrecompile", nil, game);
        assert([AZLaunchOptions(game)[@"AzaharShaderPrecompile"] isEqual:@"on"]);
        assert([AZLaunchOptions(game)[@"AzaharAsyncShaders"] isEqual:@"off"]);
        [NSUserDefaults.standardUserDefaults removeObjectForKey:@"AzaharChannelReuse"];
        assert([AZLaunchOptions(game)[@"AzaharChannelReuse"] isEqual:@"off"]);
        AZSetValue(@"AzaharChannelReuse", @"on", game);
        assert([AZLaunchOptions(game)[@"AzaharChannelReuse"] isEqual:@"on"]);
        assert([AZLaunchOptions(nil)[@"AzaharChannelReuse"] isEqual:@"off"]);
        AZSetValue(@"AzaharChannelReuse", nil, game);
        for (NSString *key in @[@"AzaharHalfRGB", @"AzaharNativePreview", @"AzaharFrameReuse"]) {
            [NSUserDefaults.standardUserDefaults removeObjectForKey:key];
            AZSetValue(key, nil, game);
            NSDictionary *baseOptions = AZLaunchOptions(game);
            assert([baseOptions[key] isEqual:@"off"]);
            assert(AZOptionTitle(key).length);
            AZSetValue(key, @"on", game);
            assert([AZLaunchOptions(game)[key] isEqual:@"on"]);
            assert([AZLaunchOptions(nil)[key] isEqual:@"off"]);
            assert(AZLaunchOptionsRequireRestart(baseOptions, AZLaunchOptions(game)));
        }
        for (NSString *key in @[@"AzaharHalfRGB", @"AzaharNativePreview", @"AzaharFrameReuse"]) {
            assert([AZLaunchOptions(game)[key] isEqual:@"on"]);
            AZSetValue(key, nil, game);
        }
        AZSetValue(@"citra_use_disk_shader_cache", @"disabled", game);
        assert([AZLaunchOptions(game)[@"citra_use_disk_shader_cache"] isEqual:@"disabled"]);
        AZSetValue(@"citra_use_disk_shader_cache", nil, game);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"on"]);
        AZSetValue(@"AzaharJITSpeed", @"linked", game);
        assert([AZLaunchOptions(game)[@"AzaharJITPreset"] isEqual:@"custom"]);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"off"]);
        AZSetValue(@"AzaharExperimentalJIT", @"on", game);
        assert([AZLaunchOptions(game)[@"AzaharJITSpeed"] isEqual:@"linked"]);
        assert([AZLaunchOptions(game)[@"AzaharWaitForJIT"] isEqual:@"off"]);
        AZSetValue(@"AzaharWaitForJIT", @"on", game);
        assert([AZLaunchOptions(game)[@"AzaharWaitForJIT"] isEqual:@"on"]);
        assert([AZLaunchOptions(nil)[@"AzaharWaitForJIT"] isEqual:@"off"]);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"on"]);
        AZSetValue(@"AzaharWaitForJIT", @"off", game);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"on"]);
        AZSetValue(@"AzaharWaitForJIT", nil, game);
        AZSetValue(@"AzaharJITPreset", @"off", nil);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"on"]);
        AZSetValue(@"AzaharJITPreset", nil, game);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"off"]);
        assert([AZLaunchOptions(game)[@"AzaharShaderJIT"] isEqual:@"off"]);
        assert([AZChoiceTitle(@"AzaharJITPreset", @"off") isEqual:@"FastInterp (no JIT)"]);
        assert([AZChoiceTitle(@"AzaharExperimentalJIT", @"off") isEqual:@"Off (FastInterp)"]);
        AZSetValue(@"AzaharJITPreset", @"combined", game);
        assert([AZLaunchOptions(game)[@"AzaharExperimentalJIT"] isEqual:@"on"]);
        assert([AZLaunchOptions(nil)[@"AzaharExperimentalJIT"] isEqual:@"off"]);
        assert([AZLaunchOptions(nil)[@"AzaharShaderJIT"] isEqual:@"off"]);
        assert([AZLaunchOptions(game)[@"AzaharShaderJIT"] isEqual:@"on"]);
        AZResetGameOptions(game);
        NSDictionary *before = AZLaunchOptions(game);
        assert([before[@"AzaharPresentation"] isEqual:@"metal_split"]);
        AZSetValue(@"AzaharPresentation", @"metal", nil);
        assert([AZLaunchOptions(game)[@"AzaharPresentation"] isEqual:@"metal"]);
        AZSetValue(@"AzaharPresentation", @"readback", game);
        assert([AZRecoveryOptions(AZLaunchOptions(game), @"vulkan")[@"AzaharPresentation"] isEqual:@"readback"]);
        AZSetValue(@"AzaharPresentation", nil, game);
        AZSetValue(@"AzaharPresentation", nil, nil);
        for (NSString *stage in @[@"vulkan", @"first-frame", @"playing"]) {
            NSDictionary *safe = AZRecoveryOptions(before, stage);
            assert([safe[@"AzaharPresentation"] isEqual:@"metal_sync"]);
            assert([safe[@"AzaharNativeLeaves"] isEqual:@"off"]);
            assert([safe[@"AzaharVulkanShaderOptimize"] isEqual:@"off"]);
            assert([safe[@"AzaharNativePreview"] isEqual:@"off"]);
            assert([AZLaunchOptions(game)[@"AzaharPresentation"] isEqual:@"metal_split"]);
        }
        assert([AZChoices(@"AzaharPresentation") containsObject:@"metal_sync"]);
        NSMutableDictionary *sync = [before mutableCopy];
        sync[@"AzaharPresentation"] = @"metal_sync";
        assert(AZLaunchOptionsRequireRestart(before, sync));
        assert([before[@"AzaharLandscapeLayout"] isEqual:@"corner"]);
        assert(![AZOptionKeys() containsObject:@"AzaharDisplayFPS"]);
        NSMutableDictionary *display = [before mutableCopy];
        display[@"citra_layout_option"] = @"default";
        display[@"citra_swap_screen"] = @"Top";
        const auto corner = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(800,350),YES,display);
        assert(corner.count == 2 && corner.touchIndex == 1);
        assert(std::abs(corner.destination[0].size.width / corner.destination[0].size.height - 5.0/3) < 0.001);
        assert(CGRectGetMinX(corner.destination[1]) > CGRectGetMaxX(corner.destination[0]));
        assert(std::abs(CGRectGetMaxX(corner.destination[1])-800) < 0.001);
        assert(std::abs(CGRectGetMaxY(corner.destination[1])-350) < 0.001);
        assert(std::abs(corner.destination[1].size.width/corner.destination[1].size.height-4.0/3) < 0.001);
        // Include each setting and the right-hand touch area, not just the button boxes.
        for (CGSize bounds : {CGSizeMake(568,284), CGSizeMake(667,339), CGSizeMake(736,357),
                              CGSizeMake(724,318), CGSizeMake(808,357), CGSizeMake(852,345)}) {
            for (NSString *size in AZChoices(@"AzaharTouchSize")) {
                for (NSString *aspect in AZChoices(@"AzaharDisplayAspect")) {
                    NSMutableDictionary *settings = [display mutableCopy];
                    settings[@"AzaharTouchSize"] = size;
                    settings[@"AzaharDisplayAspect"] = aspect;
                    const auto screen = AZMakeDisplayGeometry(CGSizeMake(400,480), bounds, YES, settings);
                    CGRect t = screen.destination[1];
                    for (auto r : AZDeck::Place(bounds.width, bounds.height, true, t.origin.x, t.origin.y)) {
                        assert(!CGRectIntersectsRect(t, CGRectMake(r.x,r.y,r.w,r.h)));
                    }
                }
            }
        }
        // Compare against the exact old corner top rectangle over many view sizes
        // and touch-size presets, including width-limited and Retina layouts.
        for (double w : {480.0, 800.0, 1200.0, 2400.0}) {
            for (double h : {260.0, 350.0, 700.0, 1050.0}) {
                for (NSString *preset in @[@"15", @"30", @"60"]) {
                    display[@"AzaharTouchSize"] = preset;
                    for (NSString *aspect in @[@"native", @"stretch"]) {
                        display[@"AzaharDisplayAspect"] = aspect;
                        const bool stretch = [aspect isEqual:@"stretch"];
                        const double ratio = [preset doubleValue]/100.0;
                        const double gap = std::min(w,h)*0.012, aw = w-gap;
                        const double th = std::min(h,aw/(stretch ? ratio*4.0/3+1 : 5.0/3+ratio*4.0/3));
                        const double bh = th*ratio, bw = bh*4/3;
                        const double tw = stretch ? aw-bw : th*5/3;
                        const CGRect oldTop = CGRectMake((w-tw-bw-gap)/2,(h-th)/2,tw,th);
                        const auto enlarged = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(w,h),YES,display);
                        assert(CGRectEqualToRect(enlarged.destination[0],oldTop));
                        const CGRect touch = enlarged.destination[1];
                        assert(touch.size.width >= bw-0.001);
                        assert(touch.size.height >= bh-0.001);
                        assert(CGRectGetMinX(touch) >= CGRectGetMaxX(oldTop)+gap-0.001);
                        assert(std::abs(CGRectGetMaxX(touch)-w) < 0.001);
                        assert(std::abs(CGRectGetMaxY(touch)-h) < 0.001);
                        if (!stretch) assert(std::abs(touch.size.width/touch.size.height-4.0/3) < 0.001);
                    }
                }
            }
        }
        display[@"AzaharTouchSize"] = @"30";
        display[@"AzaharDisplayAspect"] = @"native";
        display[@"AzaharLandscapeLayout"] = @"stacked";
        const auto stacked = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(800,350),YES,display);
        assert(stacked.count == 2 && CGRectGetMinY(stacked.destination[1]) > CGRectGetMaxY(stacked.destination[0]));
        assert(std::abs(CGRectGetMidX(stacked.destination[0])-CGRectGetMidX(stacked.destination[1])) < 0.001);
        assert(std::abs(stacked.destination[1].size.height/stacked.destination[0].size.height - 0.30) < 0.001);
        const auto retina = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(2400,1050),YES,display);
        assert(std::abs(retina.destination[0].size.width/3-stacked.destination[0].size.width) < 0.001);
        assert(std::abs(retina.destination[1].origin.y/3-stacked.destination[1].origin.y) < 0.001);
        display[@"citra_swap_screen"] = @"Bottom";
        const auto swapped = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(800,350),YES,display);
        assert(swapped.source[0].origin.y == 0.5 && swapped.source[1].origin.y == 0);
        display[@"AzaharLandscapeLayout"] = @"top_only";
        const auto single = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(800,350),YES,display);
        assert(single.count == 1 && single.touchIndex == -1);
        const auto portrait = AZMakeDisplayGeometry(CGSizeMake(1600,1920),CGSizeMake(350,800),NO,display);
        assert(portrait.count == 1 && portrait.source[0].size.width == 1 && portrait.source[0].size.height == 1);

        assert(!AZLaunchOptionsRequireRestart(before, [before copy]));
        NSMutableDictionary *live = [before mutableCopy];
        live[@"AzaharLandscapeLayout"] = @"stacked";
        assert(!AZLaunchOptionsRequireRestart(before, live));
        NSMutableDictionary *after = [before mutableCopy];
        after[@"citra_graphics_api"] = [before[@"citra_graphics_api"] isEqual:@"Vulkan"] ? @"Software" : @"Vulkan";
        assert(AZLaunchOptionsRequireRestart(before, after));
        after = [before mutableCopy];
        after[@"AzaharExperimentalJIT"] = [before[@"AzaharExperimentalJIT"] isEqual:@"on"] ? @"off" : @"on";
        assert(AZLaunchOptionsRequireRestart(before, after));

        GCController *synthetic = [GCController controllerWithExtendedGamepad];
        GCExtendedGamepad *gc = synthetic.extendedGamepad;
        [gc.buttonA setValue:1.0f];
        [gc.buttonX setValue:1.0f];
        [gc.leftTrigger setValue:0.5f];
        [gc.leftThumbstick setValueForXAxis:0.5f yAxis:1.0f];
        const auto pad = AZInput::ReadGamepad(gc);
        assert(pad.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_A));
        assert(!(pad.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_B)));
        assert(pad.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_L));
        assert(pad.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_X));
        assert(!(pad.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_Y)));
        assert(!(pad.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_L2)));
        [gc.buttonA setValue:0.0f];
        [gc.buttonX setValue:0.0f];
        [gc.buttonB setValue:1.0f];
        [gc.buttonY setValue:1.0f];
        [gc.leftTrigger setValue:0.0f];
        [gc.leftShoulder setValue:1.0f];
        const auto alternate = AZInput::ReadGamepad(gc);
        assert(alternate.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_B));
        assert(alternate.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_Y));
        assert(alternate.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_L2));
        assert(!(alternate.buttons & (1u << RETRO_DEVICE_ID_JOYPAD_L)));
        assert(pad.axes[0][0] == 16384 && pad.axes[0][1] == -32767);
    }
}
