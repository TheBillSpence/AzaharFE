#import "AZSettings.h"
#import "AZPreferences.h"
#import "AzaharEmulator.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <ImageIO/ImageIO.h>
#import "AZBuildIdentity.h"

static NSDictionary *AZBuildIdentity(NSString **status, NSString **keyOut) {
    NSBundle *bundle = NSBundle.mainBundle;
    NSURL *url = [bundle URLForResource:@"AZBuildIdentity" withExtension:@"json"];
    NSData *data = url ? [NSData dataWithContentsOfURL:url] : nil;
    NSDictionary *identity = AZReadBuildIdentity(bundle.infoDictionary, data, status, keyOut);
    NSURL *sigURL = [bundle URLForResource:@"AZBuildIdentity" withExtension:@"sig"];
    NSData *signature = sigURL ? [NSData dataWithContentsOfURL:sigURL] : nil;
    if (status && AZBuildIdentityMatchesCanonicalSource(identity)) {
        *status = AZPublisherIdentityVerified(bundle.infoDictionary, data, signature, AZPinnedPublisherKey()) ?
            @"Publisher manifest signature verified" : @"Unverified publisher · signature missing or invalid";
    }
    return identity;
}

// Public checkout links only, never Stripe API keys. Fail closed for an
// invalid live configuration; App Store builds must explicitly disable this.
static NSURL *AZSupportURL(BOOL *live) {
    NSString *mode = [NSBundle.mainBundle objectForInfoDictionaryKey:@"AZSupportMode"];
    if (live) *live = NO;
    if ([mode isEqualToString:@"sandbox"]) {
        return [NSURL URLWithString:@"https://buy.stripe.com/test_9B6dR93G08yN86r5ha83C00"];
    }
    if (![mode isEqualToString:@"live"]) return nil;
    id value = [NSBundle.mainBundle objectForInfoDictionaryKey:@"AZSupportLiveURL"];
    if (![value isKindOfClass:NSString.class]) return nil;
    NSURLComponents *parts = [NSURLComponents componentsWithString:value];
    if (![parts.scheme isEqualToString:@"https"] || ![parts.host isEqualToString:@"buy.stripe.com"] ||
        parts.user || parts.password || parts.port || parts.query || parts.fragment) return nil;
    NSString *path = parts.path;
    if (![path hasPrefix:@"/"] || path.length < 2 || [path hasPrefix:@"/test_"]) return nil;
    NSString *token = [path substringFromIndex:1];
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
        @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"];
    if ([token rangeOfCharacterFromSet:allowed.invertedSet].location != NSNotFound) return nil;
    if (live) *live = YES;
    return parts.URL;
}

@interface AZSettings () <UIDocumentPickerDelegate>
@property (nonatomic) BOOL perGame;
@property (nonatomic, strong) NSURL *pendingCoverGame;
@property (nonatomic, strong) UILabel *runtimeLabel;
@property (nonatomic, strong) NSTimer *statusTimer;
@property (nonatomic) BOOL showAdvanced;
@end

@implementation AZSettings
- (instancetype)initForGame:(BOOL)perGame {
    if ((self=[super initWithStyle:UITableViewStyleInsetGrouped])) _perGame=perGame;
    return self;
}
- (void)viewDidLoad {
    [super viewDidLoad];
    self.tableView.backgroundColor=AZNavy();
    self.tableView.tintColor=AZBlue();
    self.tableView.separatorColor=[AZBlue() colorWithAlphaComponent:0.18];
    self.tableView.rowHeight=UITableViewAutomaticDimension;
    self.tableView.estimatedRowHeight=68;
    self.tableView.accessibilityIdentifier=self.perGame ? @"gameSettings" : @"universalSettings";
    if (!self.perGame) {
        self.runtimeLabel=[UILabel new];
        self.runtimeLabel.font=[UIFont preferredFontForTextStyle:UIFontTextStyleHeadline];
        self.runtimeLabel.adjustsFontForContentSizeCategory=YES;
        self.runtimeLabel.textAlignment=NSTextAlignmentRight;
        self.runtimeLabel.textColor=AZBlue();
        self.runtimeLabel.numberOfLines=0;
        [[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(sessionStatusChanged:)
            name:@"AzaharSessionStatusChanged" object:nil];
        [self refreshStatus];
    }
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (self.runtimeLabel && !self.statusTimer) {
        __weak AZSettings *weakSelf = self;
        self.statusTimer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) {
            if (!weakSelf) { [timer invalidate]; return; }
            if (weakSelf.viewIfLoaded.window && UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
                [weakSelf refreshStatus];
        }];
    }
}
- (void)viewDidDisappear:(BOOL)animated {
    [super viewDidDisappear:animated];
    [self.statusTimer invalidate];
    self.statusTimer = nil;
}
- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self refreshStatus];
    if (!self.perGame && self.navigationController.viewControllers.firstObject == self && !self.tableView.tableFooterView) {
        UILabel *version=[[UILabel alloc] initWithFrame:CGRectMake(0,0,self.tableView.bounds.size.width,68)];
        version.text=[NSString stringWithFormat:@"azaharFE\n%@",AZVersion()];
        version.numberOfLines=2;
        version.textAlignment=NSTextAlignmentCenter;
        version.font=[UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightMedium];
        version.textColor=AZBlue();
        self.tableView.tableFooterView=version;
    }
    [self.tableView reloadData];
}
- (void)sessionStatusChanged:(NSNotification *)notification { [self refreshStatus]; }
- (void)refreshStatus { self.runtimeLabel.text=[AzaharEmulator sessionJITStatus]; }
- (NSArray<NSString *> *)keysForSection:(NSInteger)section {
    if (section == 3) return AZDisplayKeys();
    if (section == 1)
        return @[@"AzaharJITPreset", @"AzaharCompactStartup", @"AzaharGameTuning", @"citra_graphics_api", @"citra_resolution_factor",
                 @"citra_layout_option", @"citra_swap_screen", @"AzaharNativeMode", @"AzaharPresentation"];
    return @[@"AzaharExperimentalJIT", @"AzaharJITSpeed", @"AzaharShaderJIT", @"AzaharWaitForJIT", @"AzaharDeepProfile", @"AzaharSoftwareThreads", @"AzaharSoftwareRasterizer", @"AzaharAsyncShaders", @"AzaharVulkanShaderOptimize", @"AzaharHalfRGB", @"AzaharVulkanReadback",
             @"citra_use_disk_shader_cache", @"AzaharShaderPrecompile", @"AzaharRebuildInterruptedCache",
             @"AzaharFrameCompiler", @"AzaharNativeLeaves", @"AzaharAOT", @"AzaharNativePreview",
             @"AzaharChannelReuse", @"AzaharFrameReuse"];
}
- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView { return 4; }
- (BOOL)showsSupportCheckout { return !self.perGame && !self.restartOnClose && !self.sessionOptions && AZSupportURL(NULL) != nil; }
- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    if (section==0) return !self.perGame ? ([self showsSupportCheckout] ? 4 : 3) : (self.game && !self.sessionOptions ? 3 : 1);
    if (self.perGame && !self.game) return 0;
    if (section == 2) return 1 + (self.showAdvanced ? [self keysForSection:section].count : 0);
    return [self keysForSection:section].count;
}
- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    if (section==3) return self.perGame && !self.game ? nil : @"Display Options";
    if (section==2) return nil;
    if (section==0) return self.perGame ? @"Selected game" : nil;
    return self.perGame ? (self.game ? @"Settings for this game" : nil) : @"Universal Settings";
}
- (UIView *)tableView:(UITableView *)tableView viewForHeaderInSection:(NSInteger)section {
    if (section!=0 || self.perGame) return nil;
    UIView *view=[UIView new];
    UILabel *label=self.runtimeLabel;
    [view addSubview:label];
    label.translatesAutoresizingMaskIntoConstraints=NO;
    [NSLayoutConstraint activateConstraints:@[
        [label.leadingAnchor constraintEqualToAnchor:view.leadingAnchor constant:16],
        [label.trailingAnchor constraintEqualToAnchor:view.trailingAnchor constant:-18],
        [label.topAnchor constraintEqualToAnchor:view.topAnchor constant:8],
        [label.bottomAnchor constraintEqualToAnchor:view.bottomAnchor constant:-12]]];
    return view;
}
- (CGFloat)tableView:(UITableView *)tableView heightForHeaderInSection:(NSInteger)section {
    return UITableViewAutomaticDimension;
}
- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section==0 && self.perGame && !self.game) return @"Add a game to set its preferences.";
    if (section==3 && (!self.perGame || self.game)) return @"Landscape display options apply to the default dual-screen core layout. Changes do not require a core restart.";
    if (section==1 && self.sessionOptions) return @"Values used to launch this session.";
    if (section==1 && self.restartOnClose) return @"Changes are saved for the next launch. Save in-game before stopping the current session.";
    if (section==1 && (!self.perGame || self.game)) return @"Changes apply on launch. Game performance profiles keep your selected resolution.";
    return nil;
}
- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)ip {
    UITableViewCell *cell=[[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
    cell.backgroundColor=AZPanel();
    UIListContentConfiguration *content=[UIListContentConfiguration subtitleCellConfiguration];
    content.textProperties.color=UIColor.whiteColor;
    content.textProperties.numberOfLines = 0;
    content.secondaryTextProperties.color=AZBlue();
    content.secondaryTextProperties.numberOfLines=0;
    cell.accessoryType=UITableViewCellAccessoryDisclosureIndicator;
    if (self.sessionOptions) cell.accessoryType=UITableViewCellAccessoryNone;
    if (ip.section == 0 && self.perGame && ip.row == 2) {
        content.text = @"Reset game settings";
        content.secondaryText = @"Restore defaults or follow universal settings";
        content.image = [UIImage systemImageNamed:@"arrow.counterclockwise"];
    } else if (ip.section == 0 && self.perGame && ip.row == 1) {
        content.text = @"Cover art";
        content.secondaryText = AZExistingCustomArtURL(self.game) ? @"Replace or remove cover" : @"Import cover";
        content.image = [UIImage systemImageNamed:@"photo"];
    } else if (ip.section==0 && self.perGame) {
        content.text=self.game ? self.game.lastPathComponent.stringByDeletingPathExtension : @"No game selected";
        content.textProperties.numberOfLines=3;
        content.secondaryText=self.sessionOptions ? @"Current session" : (self.game ? @"Select game" : nil);
        content.image=self.game ? AZGameArt(self.game) : nil;
        if (!content.image) content.image=[UIImage systemImageNamed:@"gamecontroller"];
        content.imageProperties.maximumSize=CGSizeMake(96,128);
        content.imageProperties.cornerRadius=8;
    } else if (ip.section==0) {
        if (ip.row == 3 && [self showsSupportCheckout]) {
            content.text = @"Support AzaharFE";
            BOOL live = NO;
            AZSupportURL(&live);
            content.secondaryText = live ? @"Optional support · secure Stripe checkout" : @"Stripe sandbox · test payments only";
            content.image = [UIImage systemImageNamed:@"heart"];
            cell.accessibilityIdentifier = live ? @"supportAzaharFE" : @"supportAzaharFESandbox";
        } else if (ip.row == 2) {
            NSString *status = nil;
            AZBuildIdentity(&status, NULL);
            content.text = @"Build authenticity";
            content.secondaryText = status;
            content.image = [UIImage systemImageNamed:@"checkmark.shield"];
        } else {
            content.text=ip.row == 0 ? @"Log Data" : @"Source code on GitHub";
            content.secondaryText=ip.row == 0 ? nil : @"TheBillSpence/AzaharFE";
            content.image=[UIImage systemImageNamed:ip.row == 0 ? @"doc.text" : @"link"];
        }
    } else if (ip.section == 2 && ip.row == 0) {
        content.text = self.showAdvanced ? @"Hide advanced settings" : @"Show advanced settings";
        cell.accessoryType = UITableViewCellAccessoryNone;
    } else {
        NSString *key=[self keysForSection:ip.section][ip.row - (ip.section == 2 ? 1 : 0)];
        content.text=AZOptionTitle(key);
        NSDictionary *resolved = self.sessionOptions ?: AZLaunchOptions(self.perGame ? self.game : nil);
        NSString *value=AZChoiceTitle(key, resolved[key]);
        BOOL local = self.perGame && (AZHasOverride(key,self.game) ||
            ([key isEqual:@"AzaharJITPreset"] && (AZHasOverride(@"AzaharExperimentalJIT",self.game) ||
                                                 AZHasOverride(@"AzaharJITSpeed",self.game))));
        NSString *origin = local ? @"Game override" : @"Universal";
        if (self.sessionOptions) {
            content.secondaryText=AZChoiceTitle(key, self.sessionOptions[key]);
        } else content.secondaryText=self.perGame ? [NSString stringWithFormat:@"%@  ·  %@",value,origin] : value;
    }
    cell.contentConfiguration=content;
    return cell;
}
- (void)presentMenu:(UIAlertController *)menu row:(NSIndexPath *)ip {
    [menu addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    menu.popoverPresentationController.sourceView=self.tableView;
    menu.popoverPresentationController.sourceRect=[self.tableView rectForRowAtIndexPath:ip];
    [self presentViewController:menu animated:YES completion:nil];
}
- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)ip {
    [tableView deselectRowAtIndexPath:ip animated:YES];
    if (ip.section == 2 && ip.row == 0) {
        self.showAdvanced = !self.showAdvanced;
        [tableView reloadData];
        return;
    }
    if (self.sessionOptions) return;
    if (ip.section==0 && !self.perGame) {
        if (ip.row == 3) {
            if ([self showsSupportCheckout]) [self showSupportCheckout];
            return;
        }
        if (ip.row == 2) {
            [self showBuildIdentity];
            return;
        }
        if (ip.row == 1) {
            NSURL *url = [NSURL URLWithString:@"https://github.com/TheBillSpence/AzaharFE"];
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
            return;
        }
        UIViewController *logs=[UIViewController new]; logs.title=@"Log Data";
        UITextView *view=[UITextView new]; view.editable=NO; view.backgroundColor=AZNavy();
        view.textColor=UIColor.whiteColor; view.font=[UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
        view.textContainerInset=UIEdgeInsetsMake(16,14,20,14);
        NSString *log = [NSString stringWithContentsOfURL:AZLogURL() encoding:NSUTF8StringEncoding error:nil] ?: @"No session log yet.";
        view.text = [log stringByAppendingString:AZFlightDiagnostics()];
        logs.view=view; [self.navigationController pushViewController:logs animated:YES]; return;
    }
    if (ip.section==0) {
        if (!self.game) return;
        if (ip.row == 2) {
            NSURL *game = self.game;
            UIAlertController *reset = [UIAlertController alertControllerWithTitle:@"Reset this game’s settings?"
                message:@"Only this game’s preferences will change. Saves, states and cover art stay in place."
                preferredStyle:UIAlertControllerStyleActionSheet];
            [reset addAction:[UIAlertAction actionWithTitle:@"Restore app defaults"
                style:UIAlertActionStyleDestructive handler:^(UIAlertAction *action) {
                    AZRestoreGameDefaults(game);
                    self.showAdvanced = NO;
                    [tableView reloadData];
                }]];
            [reset addAction:[UIAlertAction actionWithTitle:@"Use universal settings"
                style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
                    AZResetGameOptions(game);
                    self.showAdvanced = NO;
                    [tableView reloadData];
                }]];
            [self presentMenu:reset row:ip];
            return;
        }
        if (ip.row == 1) {
            [self manageCoverAtIndexPath:ip];
            return;
        }
        UIAlertController *menu=[UIAlertController alertControllerWithTitle:@"Game profile" message:nil preferredStyle:UIAlertControllerStyleActionSheet];
        for (NSURL *url in self.games) {
            [menu addAction:[UIAlertAction actionWithTitle:url.lastPathComponent.stringByDeletingPathExtension style:UIAlertActionStyleDefault handler:^(UIAlertAction *a){
                self.game=url; if (self.selectGame) self.selectGame(url); [tableView reloadData];
            }]];
        }
        [self presentMenu:menu row:ip]; return;
    }
    NSString *key=[self keysForSection:ip.section][ip.row - (ip.section == 2 ? 1 : 0)]; NSURL *url=self.perGame ? self.game : nil;
    UIAlertController *menu=[UIAlertController alertControllerWithTitle:AZOptionTitle(key)
        message:[key isEqual:@"AzaharCompactStartup"] ? @"Reserve smaller Fastmem and Hyper caches and limit compiler concurrency. After an interrupted launch the same game retries with lighter settings for one session. Turn off to restore the original startup policy." :
                [key isEqual:@"AzaharGameTuning"] ? @"Recognized Vulkan games can skip unused shader stages, simplify alpha tests or reuse identical vertex data. Your resolution stays the same. Detailed profiling records the work saved. Reopen the game to apply." :
                [key isEqual:@"AzaharPresentation"] ? @"Split Async Metal is the default. After an interrupted graphics startup, Low-memory startup retries once with Direct Metal. CPU readback is the compatibility mode. Reopen the game to switch." :
                [key isEqual:@"AzaharTouchSize"] ? @"Bottom touchscreen height relative to the main screen in landscape." :
                [key isEqual:@"AzaharWaitForJIT"] ? @"Off starts immediately and keeps checking for StikDebug during play when CPU JIT is requested. On allows 15 seconds before starting. A matching native library takes priority. Turn off Bundled native code to use JIT instead." :
                [key isEqual:@"AzaharShaderJIT"] ? @"Native ARM64 vertex shader JIT for CPU-executed shaders and TEV/alpha JIT for the software rasterizer. Vulkan uses GPU shaders for accelerated draws. Requires JIT permission; reopen to apply." :
                [key isEqual:@"AzaharSoftwareRasterizer"] ? @"Optimized uses a dedicated raster workgroup, runs small triangles inline and rejects safe hidden pixels before shading. Reference retains the previous dispatch and pixel path. Reopen the game to apply." :
                [key isEqual:@"citra_use_disk_shader_cache"] ? @"Vulkan: store and reload encountered shaders and pipeline descriptions. Keep this enabled for faster repeat launches. Software rendering does not use this cache." :
                [key isEqual:@"AzaharShaderPrecompile"] ? @"On: finish building previously cached Vulkan pipelines before gameplay, with a progress bar. Off: load the shader cache but build pipelines on demand. Requires Vulkan and the shader disk cache. New shaders still compile during gameplay. Reopen the game to apply." :
                [key isEqual:@"AzaharFrameCompiler"] ? @"On by default. Compile repeated 3DS graphics commands and draw both screens together in compatible Vulkan layouts. Reopen the game to apply." :
                [key isEqual:@"AzaharNativeLeaves"] ? @"On by default. Combine short arithmetic functions into fewer native instructions when CPU JIT is active. Reopen the game to apply." :
                [key isEqual:@"AzaharNativeMode"] ? @"Automatic speeds up mapped memory, dispatch and clock reads with a matching library. The Metal tests work across all ten profiles with split async Metal, with or without a bundled library. Smoothing blends frames and can add blur or latency. Compatibility uses the previous bundled CPU path. Reopen to apply." :
                [key isEqual:@"AzaharAOT"] ? @"Uses the matching ARM64 game library built into your IPA. Other titles keep their CPU settings. Turn off and reopen to compare performance." :
                [key isEqual:@"AzaharNativePreview"] ? @"Scan supported games for short arithmetic and memory routines when no matching ARM64 library is running. Keep Native game functions on for JIT. Detailed profiling counts memory routine executions and adds overhead. Reopen to apply." :
                [key isEqual:@"AzaharFrameReuse"] ? @"Experimental. Keep the previous result of unchanged Vulkan texture and screen transfers. Turn off if graphics appear stale. Reopen the game to apply." :
                [key isEqual:@"AzaharChannelReuse"] ? @"Experimental. Reuse saved colour or transparency when a game reads back part of the image it is drawing. Reopen the game to apply. Turn this off if colours or effects look wrong." :
                [key isEqual:@"AzaharVulkanReadback"] ? @"Pipelined readback polls three persistent staging buffers instead of blocking each frame. Synchronous preserves the compatibility path. Reopen the game to apply." :
                [key isEqual:@"AzaharRebuildInterruptedCache"] ? @"If a previous shader cache load was interrupted, rebuild only that title’s Vulkan shader caches on launch. Does not delete saves. Off retains the existing recovery behavior." :
                [key isEqual:@"AzaharHalfRGB"] ? @"Off by default. Uses lower precision for some color calculations on supported devices with Vulkan shader specialization enabled. Colors may change. Reopen the game to apply." :
                [key isEqual:@"AzaharVulkanShaderOptimize"] ? @"On by default. Skips unused parts of Vulkan shaders. This can take longer the first time shaders compile. Works without StikDebug. Reopen to apply." :
                 [key isEqual:@"AzaharAsyncShaders"] ? @"Experimental Vulkan-only background shader compilation. It can reduce stalls but may temporarily omit graphics. Off is recommended for stability." :
                [key isEqual:@"AzaharJITPreset"] ? @"Automatic combines guarded Fastmem, CPU JIT and both shader JIT paths. FastInterp runs without debugger permission. If CPU JIT is unavailable, FastInterp is used instead. Graphics API remains separately selectable. " :
                [key isEqual:@"AzaharExperimentalJIT"] ? @"Requires StikDebug permission. Connect before launch for CPU and shader JIT. A later connection can activate CPU JIT during play." :
                ([key isEqual:@"AzaharJITSpeed"] ? @"Hyper and Fastmem use 64 MiB primary and 16 MiB secondary caches with Low-memory startup, or 128 MiB and 32 MiB with it off, and full scheduler slices. Fastmem maps eligible RAM into a guest-address window; relaxed FP also reduces numerical accuracy. Experimental; back up saves and relaunch." :
                 ([key isEqual:@"AzaharDeepProfile"] ? @"Opt in to 5-second timing reports for CPU, JIT, HLE, PICA, software rasterization, and audio, without running an extra synthetic JIT. Profiling itself costs CPU time. Restart to apply." :
                 ([key isEqual:@"AzaharSoftwareThreads"] ? @"Choose the number of software PICA graphics worker threads. Automatic uses the current device behavior; compare the same scene to choose. Restart to apply." :
                 ([key isEqual:@"citra_graphics_api"] ? @"Vulkan uses MoltenVK to accelerate PICA200 3D rendering on the iPhone GPU. Highly experimental: it can fail to launch or render incorrectly. Software is always available as a safe fallback. Relaunch to apply." :
                 ([key isEqual:@"citra_resolution_factor"] ? @"1× is native 3DS resolution. With software graphics, 2×–4× upscale the image rather than rendering extra 3D detail. Higher settings cost memory and performance. Relaunch the game to apply." : nil)))))
        preferredStyle:UIAlertControllerStyleActionSheet];
    if (url) [menu addAction:[UIAlertAction actionWithTitle:@"Use universal setting" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a){
        AZSetValue(key,nil,url); [tableView reloadData];
    }]];
    for (NSString *value in AZChoices(key)) {
        [menu addAction:[UIAlertAction actionWithTitle:AZChoiceTitle(key, value) style:UIAlertActionStyleDefault handler:^(UIAlertAction *a){
            BOOL individual = [key isEqual:@"AzaharExperimentalJIT"] || [key isEqual:@"AzaharJITSpeed"] || [key isEqual:@"AzaharShaderJIT"];
            BOOL customize = individual || ([key isEqual:@"AzaharJITPreset"] && [value isEqual:@"custom"]);
            if (customize && ![AZValue(@"AzaharJITPreset",url) isEqual:@"custom"]) {
                NSDictionary *current = AZLaunchOptions(url);
                AZSetValue(@"AzaharExperimentalJIT", current[@"AzaharExperimentalJIT"], url);
                AZSetValue(@"AzaharShaderJIT", current[@"AzaharShaderJIT"], url);
                AZSetValue(@"AzaharJITSpeed", current[@"AzaharJITSpeed"], url);
                AZSetValue(@"AzaharJITPreset", @"custom", url);
            }
            AZSetValue(key,value,url);
            if ([key isEqual:@"AzaharJITPreset"] && [value isEqual:@"custom"]) self.showAdvanced = YES;
            [tableView reloadData];
        }]];
    }
    [self presentMenu:menu row:ip];
}
- (void)showSupportCheckout {
    BOOL live = NO;
    NSURL *url = AZSupportURL(&live);
    if (!url) return;
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Support AzaharFE"
        message:live ? @"Support development with an optional real payment via Stripe. All emulator features remain free; no payment unlocks features. Stripe handles payment information." : @"This is a Stripe sandbox preview. No real money will be accepted. Use Stripe test card details only. Supporting development is entirely optional; all emulator features remain free."
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:live ? @"Open secure checkout" : @"Open test checkout" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *action) {
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:^(BOOL success) {
                if (!success && self.viewIfLoaded.window) {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        UIAlertController *error = [UIAlertController alertControllerWithTitle:@"Checkout unavailable"
                            message:@"The Stripe checkout could not be opened. Try again later."
                            preferredStyle:UIAlertControllerStyleAlert];
                        [error addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleCancel handler:nil]];
                        [self presentViewController:error animated:YES completion:nil];
                    });
                }
            }];
        }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)showBuildIdentity {
    NSString *status = nil;
    NSDictionary *identity = AZBuildIdentity(&status, NULL);
    NSString *message = [NSString stringWithFormat:
        @"%@\n\nRepository: %@\nCommit: %@\nBuild: %@\n\nThe public build fingerprint is shown on the GitHub workflow page, not in this screen. The publisher signature verifies the manifest only. Verify the original unsigned IPA against GitHub's signed attestation before sideloading. Re-signing changes the IPA. No activation or gameplay restriction.",
        status, identity[@"repository"] ?: @"Unknown", identity[@"commit"] ?: @"Unknown",
        identity[@"build"] ?: @"Unknown"];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"AzaharFE build authenticity"
        message:message preferredStyle:UIAlertControllerStyleAlert];
    id run = identity[@"run_id"];
    if ([identity[@"repository"] isEqual:@"TheBillSpence/AzaharFE"] &&
        [run isKindOfClass:NSString.class] && [run length] > 0 && [run length] < 24 &&
        [run rangeOfCharacterFromSet:[NSCharacterSet.decimalDigitCharacterSet invertedSet]].location == NSNotFound) {
        [alert addAction:[UIAlertAction actionWithTitle:@"View build key on GitHub" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *a) {
                NSURL *url = [NSURL URLWithString:[@"https://github.com/TheBillSpence/AzaharFE/actions/runs/" stringByAppendingString:run]];
                if (url) [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
            }]];
    }
    [alert addAction:[UIAlertAction actionWithTitle:@"Verification instructions" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *a) {
            NSURL *url = [NSURL URLWithString:@"https://github.com/TheBillSpence/AzaharFE/blob/SUPER-EXPERIMENTAL-DISPLAY/SECURITY.md"];
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
        }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Close" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)chooseCoverForGame:(NSURL *)game {
    self.pendingCoverGame = game;
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
        initForOpeningContentTypes:@[UTTypeImage] asCopy:YES];
    picker.delegate = self;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)showCoverError:(NSString *)message {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Couldn’t update cover"
        message:message preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)manageCoverAtIndexPath:(NSIndexPath *)ip {
    NSURL *game = self.game;
    if (!AZExistingCustomArtURL(game)) {
        [self chooseCoverForGame:game];
        return;
    }
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:@"Cover art"
        message:game.lastPathComponent.stringByDeletingPathExtension preferredStyle:UIAlertControllerStyleActionSheet];
    [menu addAction:[UIAlertAction actionWithTitle:@"Replace Cover" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *action) { [self chooseCoverForGame:game]; }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Remove Cover" style:UIAlertActionStyleDestructive
        handler:^(UIAlertAction *action) {
            NSError *error = nil;
            if (!AZRemoveCustomArt(game, &error)) [self showCoverError:error.localizedDescription];
            [self.tableView reloadData];
        }]];
    [self presentMenu:menu row:ip];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    self.pendingCoverGame = nil;
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    NSURL *game = self.pendingCoverGame;
    self.pendingCoverGame = nil;
    NSURL *url = urls.firstObject;
    if (!url || !game || ![NSFileManager.defaultManager fileExistsAtPath:game.path]) return;
    BOOL scoped = [url startAccessingSecurityScopedResource];
    CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
    NSDictionary *options = @{(__bridge NSString *)kCGImageSourceCreateThumbnailFromImageAlways:@YES,
        (__bridge NSString *)kCGImageSourceCreateThumbnailWithTransform:@YES,
        (__bridge NSString *)kCGImageSourceThumbnailMaxPixelSize:@768};
    CGImageRef thumb = src ? CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)options) : NULL;
    NSData *jpeg = thumb ? UIImageJPEGRepresentation([UIImage imageWithCGImage:thumb], 0.88) : nil;
    if (thumb) CGImageRelease(thumb);
    if (src) CFRelease(src);
    if (scoped) [url stopAccessingSecurityScopedResource];
    NSError *error = nil;
    if ([jpeg writeToURL:AZCustomArtURL(game) options:NSDataWritingAtomic error:&error]) {
        [self.tableView reloadData];
    } else {
        [self showCoverError:error.localizedDescription ?: @"Choose a valid image."];
    }
}
@end
