#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <AVFoundation/AVFoundation.h>
#import <GameController/GameController.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import "AZDisplayGeometry.h"
#include "AZDeckLayout.h"
#import "AzaharEmulator.h"
#import "AZPreferences.h"
#import "AZSettings.h"
#import "AZBuildIdentity.h"
#import "AZSaveTransfer.h"
#import "AZNavigationController.h"
#include "AZGameInput.h"

static NSArray<NSString *> *GameExtensions(void) {
    return @[@"3ds", @"3dsx", @"z3dsx", @"elf", @"axf", @"cci", @"zcci",
             @"cxi", @"zcxi", @"app", @"bcci", @"bcxi"];
}

static NSURL *GamesDirectory(void) {
    NSURL *documents = [[NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
        inDomains:NSUserDomainMask] firstObject];
    NSURL *folder = [documents URLByAppendingPathComponent:@"Games" isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:folder
        withIntermediateDirectories:YES attributes:nil error:NULL];
    return folder;
}

static UIImage *CoverThumbnail(NSURL *game) {
    UIImage *cover = AZGameArt(game);
    if (!cover) return nil;
    CGSize size = CGSizeMake(48, 64);
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:size];
    return [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
        CGFloat scale = MIN(size.width / cover.size.width, size.height / cover.size.height);
        CGSize scaled = CGSizeMake(cover.size.width * scale, cover.size.height * scale);
        [cover drawInRect:CGRectMake((size.width-scaled.width)/2, (size.height-scaled.height)/2,
                                    scaled.width, scaled.height)];
    }];
}

static UILabel *MakeLabel(NSString *text, CGFloat size) {
    UILabel *label = [UILabel new];
    label.text = text;
    label.textColor = UIColor.whiteColor;
    label.font = [UIFont systemFontOfSize:size];
    label.textAlignment = NSTextAlignmentCenter;
    label.numberOfLines = 0;
    label.translatesAutoresizingMaskIntoConstraints = NO;
    return label;
}

@interface AZTouchScreen : UIImageView
@property (nonatomic, weak) AzaharEmulator *host;
@property (nonatomic, strong) UIImage *frameImage;
@property (nonatomic, strong) CAMetalLayer *metalPanel;
@property (nonatomic, strong) CALayer *topPanel;
@property (nonatomic, strong) CALayer *bottomPanel;
@property (nonatomic) CGSize frameSize;
@property (nonatomic) BOOL landscape;
@property (nonatomic) BOOL metalVisible;
@property (nonatomic, copy) NSDictionary *displayOptions;
- (void)displayFrame:(UIImage *)image;
- (void)displayMetalWidth:(unsigned)width height:(unsigned)height;
- (void)configureLandscape:(BOOL)landscape options:(NSDictionary *)options;
- (CAMetalLayer *)prepareMetal;
- (void)resetPresentation;
@end

@implementation AZTouchScreen
- (void)resetPresentation {
    [self.metalPanel removeFromSuperlayer];
    self.metalPanel = nil;
    [self displayFrame:nil];
}
- (CAMetalLayer *)prepareMetal {
    if (!self.metalPanel) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return nil;
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        // Preserve build #11 Retina surface scale and filtering.
        layer.contentsScale = self.window ? self.window.screen.scale : UIScreen.mainScreen.scale;
        layer.minificationFilter = kCAFilterLinear;
        layer.magnificationFilter = kCAFilterLinear;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.opaque = YES;
        layer.maximumDrawableCount = 3;
        layer.presentsWithTransaction = NO;
        layer.allowsNextDrawableTimeout = YES;
        [self.layer addSublayer:layer];
        self.metalPanel = layer;
    }
    self.metalVisible = YES;
    self.metalPanel.hidden = NO;
    [self setNeedsLayout];
    return self.metalPanel;
}

- (void)configureLandscape:(BOOL)landscape options:(NSDictionary *)options {
    if (_landscape == landscape && [_displayOptions isEqual:options]) return;
    [self.host setPointerX:0 y:0 pressed:NO];
    _landscape = landscape;
    _displayOptions = [options copy];
    [self setNeedsLayout];
}

- (AZDisplayGeometry)geometry {
    return AZMakeDisplayGeometry(self.frameSize,self.bounds.size,self.landscape,self.displayOptions);
}

- (void)displayFrame:(UIImage *)image {
    const CGSize previous = self.frameSize;
    const BOOL wasMetal = self.metalVisible;
    self.frameImage = image;
    self.frameSize = image ? image.size : CGSizeZero;
    self.metalVisible = NO;
    self.metalPanel.hidden = YES;
    if (!self.topPanel) {
        self.topPanel = [CALayer layer];
        self.bottomPanel = [CALayer layer];
        self.topPanel.contentsGravity = kCAGravityResize;
        self.bottomPanel.contentsGravity = kCAGravityResize;
        [self.layer addSublayer:self.topPanel];
        [self.layer addSublayer:self.bottomPanel];
    }
    self.image = nil;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.topPanel.contents = self.bottomPanel.contents = image ? (__bridge id)image.CGImage : nil;
    [CATransaction commit];
    if (wasMetal || !CGSizeEqualToSize(previous,self.frameSize) || !image) [self setNeedsLayout];
}

- (void)displayMetalWidth:(unsigned)width height:(unsigned)height {
    self.frameImage = nil;
    self.image = nil;
    self.frameSize = CGSizeMake(width,height);
    self.metalVisible = YES;
    self.metalPanel.hidden = NO;
    [self setNeedsLayout];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    const auto geometry = [self geometry];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CGFloat scale = self.window ? self.window.screen.scale : UIScreen.mainScreen.scale;
    self.metalPanel.contentsScale = scale;
    self.metalPanel.frame = self.bounds;
    CGSize drawableSize = CGSizeMake(std::lround(self.bounds.size.width*scale),
                                    std::lround(self.bounds.size.height*scale));
    if (drawableSize.width > 0 && drawableSize.height > 0 &&
        !CGSizeEqualToSize(self.metalPanel.drawableSize,drawableSize))
        self.metalPanel.drawableSize = drawableSize;
    self.topPanel.hidden = self.metalVisible || !geometry.count;
    self.bottomPanel.hidden = self.metalVisible || geometry.count < 2;
    if (geometry.count) {
        self.topPanel.frame = geometry.destination[0];
        self.topPanel.contentsRect = geometry.source[0];
    }
    if (geometry.count > 1) {
        self.bottomPanel.frame = geometry.destination[1];
        self.bottomPanel.contentsRect = geometry.source[1];
    }
    [CATransaction commit];
}

- (void)updateTouch:(UITouch *)touch {
    CGPoint p = [touch locationInView:self];
    const auto geometry = [self geometry];
    if (geometry.touchIndex < 0) {
        [self.host setPointerX:0 y:0 pressed:NO];
        return;
    }
    CGRect target = geometry.destination[geometry.touchIndex];
    if (CGRectIsEmpty(target) || !CGRectContainsPoint(target,p)) {
        [self.host setPointerX:0 y:0 pressed:NO];
        return;
    }
    CGRect source = geometry.source[geometry.touchIndex];
    const double u = source.origin.x + source.size.width * (p.x-target.origin.x)/target.size.width;
    const double v = source.origin.y + source.size.height * (p.y-target.origin.y)/target.size.height;
    [self.host setPointerX:AZInput::Axis(u*2-1) y:AZInput::Axis(v*2-1) pressed:YES];
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self updateTouch:touches.anyObject];
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self updateTouch:touches.anyObject];
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self.host setPointerX:0 y:0 pressed:NO];
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self.host setPointerX:0 y:0 pressed:NO];
}
@end

@interface AZCirclePad : UIControl
@property (nonatomic, weak) AzaharEmulator *host;
@property (nonatomic) CGPoint deflection;
@property (nonatomic, strong) UITouch *activeTouch;
- (void)centerStick;
@end

@implementation AZCirclePad
- (void)drawRect:(CGRect)rect {
    CGRect b = self.bounds;
    const CGFloat diameter = MIN(b.size.width, b.size.height) - 4;
    CGPoint c = CGPointMake(CGRectGetMidX(b), CGRectGetMidY(b));
    UIColor *rim = [AZBlue() colorWithAlphaComponent:.58];
    UIBezierPath *base = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(c.x-diameter/2, c.y-diameter/2, diameter, diameter)];
    [[AZNavy() colorWithAlphaComponent:.9] setFill];
    [base fill];
    [rim setStroke]; base.lineWidth = 1.5; [base stroke];
    UIBezierPath *inner = [UIBezierPath bezierPathWithOvalInRect:CGRectInset(base.bounds, 6, 6)];
    [[AZBlue() colorWithAlphaComponent:.25] setStroke]; inner.lineWidth = 1; [inner stroke];
    const CGFloat thumb = diameter * 0.46;
    const CGFloat travel = (diameter - thumb) / 2;
    UIBezierPath *knob = [UIBezierPath bezierPathWithOvalInRect:CGRectMake(
        c.x + self.deflection.x * travel - thumb/2, c.y + self.deflection.y * travel - thumb/2, thumb, thumb)];
    [AZBlue() setFill]; [knob fill];
    [[UIColor colorWithWhite:0.92 alpha:0.7] setStroke]; knob.lineWidth = 1.5; [knob stroke];
}
- (void)moveStick:(UITouch *)touch {
    CGPoint p = [touch locationInView:self];
    CGRect b = self.bounds;
    const CGFloat radius = MAX(1.0, MIN(b.size.width, b.size.height) / 2);
    const auto [x, y] = AZInput::CircleDeflection(p.x - CGRectGetMidX(b), p.y - CGRectGetMidY(b), radius);
    self.deflection = CGPointMake(x, y);
    [self.host setCircleX:AZInput::Axis(x) y:AZInput::Axis(y) pressed:YES];
    [self setNeedsDisplay];
}
- (void)centerStick {
    self.activeTouch = nil;
    self.deflection = CGPointZero;
    [self.host setCircleX:0 y:0 pressed:NO];
    [self setNeedsDisplay];
}
// Own one touch from down to up, including drags outside the pad bounds.
// Do not rely on UIControl tracking/cancellation heuristics.
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (self.activeTouch) return;
    self.activeTouch = touches.anyObject;
    if (self.activeTouch) [self moveStick:self.activeTouch];
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (self.activeTouch && [touches containsObject:self.activeTouch]) [self moveStick:self.activeTouch];
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (self.activeTouch && [touches containsObject:self.activeTouch]) [self centerStick];
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    if (self.activeTouch && [touches containsObject:self.activeTouch]) [self centerStick];
}
@end

// Original handheld-inspired controls: separate diamond and cross clusters,
// tactile pressed states and unobtrusive graphite styling.
@interface AZPadButton : UIButton
@property (nonatomic) NSUInteger position;
@property (nonatomic, strong) UIColor *accent;
@end
@implementation AZPadButton
- (void)setHighlighted:(BOOL)highlighted {
    [super setHighlighted:highlighted];
    [self setNeedsDisplay];
}
- (void)drawRect:(CGRect)rect {
    const NSUInteger i = self.position;
    if (i < 4 && !self.highlighted) return;
    const BOOL face = i >= 4 && i < 8;
    UIColor *tint = self.accent ?: AZBlue();
    const CGFloat inset = self.highlighted ? 2.7 : (i < 4 ? 0.5 : 1.2);
    CGRect r = CGRectInset(self.bounds, inset, inset);
    UIBezierPath *shape = face ? [UIBezierPath bezierPathWithOvalInRect:r] :
        [UIBezierPath bezierPathWithRoundedRect:r cornerRadius:i<4 ? 6 : CGRectGetHeight(r)/2];
    CGContextRef c = UIGraphicsGetCurrentContext();
    CGContextSaveGState(c);
    [shape addClip];
    UIColor *top = self.highlighted ? [tint colorWithAlphaComponent:0.72] :
        [UIColor colorWithRed:0.17 green:0.25 blue:0.37 alpha:0.96];
    UIColor *bottom = [UIColor colorWithRed:0.045 green:0.078 blue:0.15 alpha:0.96];
    NSArray *colors = @[(id)top.CGColor,(id)bottom.CGColor];
    CGGradientRef fill = CGGradientCreateWithColors(NULL, (__bridge CFArrayRef)colors, NULL);
    CGContextDrawLinearGradient(c, fill, CGPointZero, CGPointMake(0,CGRectGetHeight(r)), 0);
    CGGradientRelease(fill);
    CGContextRestoreGState(c);
    [[tint colorWithAlphaComponent:self.highlighted ? 1 : (face ? .62 : .28)] setStroke];
    shape.lineWidth = face ? 1.25 : .9;
    [shape stroke];
}
@end

@interface AZControllerDeck : UIView
@property (nonatomic, strong) AZCirclePad *stick;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, AZPadButton *> *buttons;
@property (nonatomic) BOOL landscape;
@property (nonatomic) CGPoint cornerOrigin;
@end
@implementation AZControllerDeck
- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event {
    UIView *hit = [super hitTest:point withEvent:event];
    return hit == self ? nil : hit;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    auto layout = AZDeck::Place(self.bounds.size.width, self.bounds.size.height, self.landscape,
                                self.cornerOrigin.x, self.cornerOrigin.y);
    for (AZPadButton *button in self.buttons.allValues) {
        auto r = layout[button.position];
        button.frame = CGRectMake(r.x,r.y,r.w,r.h);
        button.titleLabel.font = [UIFont systemFontOfSize:button.position >= 12 ? 11 :
            (button.position < 8 ? MIN(21.,r.h*.47) : 14) weight:UIFontWeightBold];
    }
    auto stick = layout[14];
    self.stick.frame = CGRectMake(stick.x,stick.y,stick.w,stick.h);
    [self setNeedsDisplay];
}
- (void)drawRect:(CGRect)rect {
    // One continuous cross beneath four independent multi-touch targets.
    auto pad = AZDeck::Place(self.bounds.size.width, self.bounds.size.height, self.landscape)[0];
    const CGFloat d = pad.w;
    if (d < 2) return;
    CGContextRef c = UIGraphicsGetCurrentContext();
    CGContextSaveGState(c);
    CGContextTranslateCTM(c,pad.x,pad.y);
    UIBezierPath *path = [UIBezierPath bezierPath];
    [path moveToPoint:CGPointMake(0,0)];
    for (auto p : {CGPointMake(d,0),CGPointMake(d,d),CGPointMake(2*d,d),CGPointMake(2*d,2*d),
                    CGPointMake(d,2*d),CGPointMake(d,3*d),CGPointMake(0,3*d),CGPointMake(0,2*d),
                    CGPointMake(-d,2*d),CGPointMake(-d,d),CGPointMake(0,d)})
        [path addLineToPoint:p];
    [path closePath];
    path.lineJoinStyle = kCGLineJoinRound;
    path.lineWidth = 3;
    [[AZBlue() colorWithAlphaComponent:.35] setStroke];
    [path stroke];
    [AZPanel() setFill];
    [path fill];
    [[AZBlue() colorWithAlphaComponent:.28] setStroke];
    [[UIBezierPath bezierPathWithOvalInRect:CGRectMake(.32*d,1.32*d,.36*d,.36*d)] stroke];
    CGContextRestoreGState(c);
}
@end

@interface AZDisplayMenu : UITableViewController
@property (nonatomic, strong) NSURL *game;
@property (nonatomic, copy) void (^changed)(void);
@end

@implementation AZDisplayMenu
- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return AZDisplayKeys().count;
}
- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
    NSString *key = AZDisplayKeys()[indexPath.row];
    cell.textLabel.text = AZOptionTitle(key);
    cell.detailTextLabel.text = AZChoiceTitle(key,AZValue(key,self.game));
    cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    return cell;
}
- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    NSString *key = AZDisplayKeys()[indexPath.row];
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:AZOptionTitle(key)
        message:nil preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSString *value in AZChoices(key)) {
        [menu addAction:[UIAlertAction actionWithTitle:AZChoiceTitle(key,value)
            style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
                AZSetValue(key,value,self.game);
                if (self.changed) self.changed();
                [tableView reloadData];
            }]];
    }
    [menu addAction:[UIAlertAction actionWithTitle:@"Use universal setting" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *action) {
            AZSetValue(key,nil,self.game);
            if (self.changed) self.changed();
            [tableView reloadData];
        }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    menu.popoverPresentationController.sourceView = tableView;
    menu.popoverPresentationController.sourceRect = [tableView rectForRowAtIndexPath:indexPath];
    [self presentViewController:menu animated:YES completion:nil];
}
@end

@interface AzaharGameViewController : UIViewController <AzaharEmulatorDelegate, UIAdaptivePresentationControllerDelegate, AZGameplayNavigation>
- (instancetype)initWithGame:(NSURL *)game;
@end

@interface AzaharGameViewController ()
@property (nonatomic, strong) NSURL *game;
@property (nonatomic, strong) AzaharEmulator *host;
@property (nonatomic, strong) AZTouchScreen *screen;
@property (nonatomic, strong) AZCirclePad *circlePad;
@property (nonatomic, strong) AZControllerDeck *controls;
@property (nonatomic) BOOL settingsOpen;
@property (nonatomic) BOOL restartPending;
@property (nonatomic) BOOL leavingGame;
@property (nonatomic) BOOL overlayOpen;
@property (nonatomic) BOOL stateWorking;
@property (nonatomic, strong) UIButton *compactStates;
- (void)finishStop;
- (void)showStateActions:(NSUInteger)slot;
- (void)runState:(AZStateAction)action slot:(NSUInteger)slot;
@property (nonatomic, copy) NSDictionary<NSString *, NSString *> *settingsSnapshot;
@property (nonatomic, copy) NSDictionary<NSString *, NSString *> *previousOptions;
@property (nonatomic, copy) NSDictionary<NSString *, NSString *> *pendingOptions;
@property (nonatomic) BOOL audioInterrupted;
@property (nonatomic) BOOL leavingNavigation;
@property (nonatomic, strong) UILabel *status;
@property (nonatomic, strong) UIView *shaderProgressPanel;
@property (nonatomic, strong) UILabel *shaderProgressLabel;
@property (nonatomic, strong) UIProgressView *shaderProgress;
@property (nonatomic, strong) UIView *compactToolbar;
@property (nonatomic, strong) UIButton *compactBack;
@property (nonatomic, strong) UIButton *compactDisplay;
@property (nonatomic, strong) UIButton *compactSettings;
@property (nonatomic, strong) UIButton *compactStop;
@property (nonatomic, assign) BOOL started;
@end

@implementation AzaharGameViewController

- (instancetype)initWithGame:(NSURL *)game {
    if ((self = [super init])) self.game = game;
    return self;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    // Keep long ROM filenames from competing with the navigation back button.
    self.title = nil;
    self.view.backgroundColor = AZNavy();
    self.navigationItem.largeTitleDisplayMode = UINavigationItemLargeTitleDisplayModeNever;

    UIBarButtonItem *gear = [[UIBarButtonItem alloc]
        initWithImage:[UIImage systemImageNamed:@"gearshape"]
        style:UIBarButtonItemStylePlain target:self action:@selector(showSettings)];
    gear.accessibilityLabel = @"Session settings";
    UIBarButtonItem *stop = [[UIBarButtonItem alloc]
        initWithTitle:@"Stop" style:UIBarButtonItemStylePlain
        target:self action:@selector(stopGame)];
    stop.tintColor = UIColor.systemRedColor;
    stop.accessibilityLabel = @"Stop game and return to library";
    self.navigationItem.rightBarButtonItems = @[gear, stop];
    UIBarButtonItem *display = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"rectangle.on.rectangle"]
        style:UIBarButtonItemStylePlain target:self action:@selector(showDisplayOptions)];
    display.accessibilityLabel = @"Display options";
    UIBarButtonItem *states = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"clock.arrow.circlepath"]
        style:UIBarButtonItemStylePlain target:self action:@selector(showStateSlots)];
    states.accessibilityLabel = @"Save states";
    self.navigationItem.hidesBackButton = YES;
    UIBarButtonItem *back = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"chevron.left"]
        style:UIBarButtonItemStylePlain target:self action:@selector(compactBackPressed)];
    back.accessibilityLabel = @"Return to library";
    self.navigationItem.leftBarButtonItems = @[back, display, states];
    NSNotificationCenter *notifications = NSNotificationCenter.defaultCenter;
    [notifications addObserver:self selector:@selector(appInactive:) name:UIApplicationWillResignActiveNotification object:nil];
    [notifications addObserver:self selector:@selector(appActive:) name:UIApplicationDidBecomeActiveNotification object:nil];
    [notifications addObserver:self selector:@selector(screenshotTaken:) name:UIApplicationUserDidTakeScreenshotNotification object:nil];
    [notifications addObserver:self selector:@selector(audioInterrupted:) name:AVAudioSessionInterruptionNotification object:nil];
    [notifications addObserver:self selector:@selector(audioReset:) name:AVAudioSessionMediaServicesWereResetNotification object:nil];
    [notifications addObserver:self selector:@selector(controllerChanged:) name:GCControllerDidConnectNotification object:nil];
    [notifications addObserver:self selector:@selector(controllerChanged:) name:GCControllerDidDisconnectNotification object:nil];
    self.screen = [AZTouchScreen new];
    self.screen.userInteractionEnabled = YES;
    self.screen.contentMode = UIViewContentModeScaleAspectFit;
    self.screen.backgroundColor = UIColor.blackColor;
    self.screen.layer.cornerRadius = 10;
    self.screen.clipsToBounds = YES;
    self.screen.translatesAutoresizingMaskIntoConstraints = YES;
    [self.screen setContentCompressionResistancePriority:UILayoutPriorityDefaultLow
                                                   forAxis:UILayoutConstraintAxisVertical];
    [self.view addSubview:self.screen];

    self.status = MakeLabel(@"Starting Azahar...\nExperimental JIT test", 12);
    self.status.translatesAutoresizingMaskIntoConstraints = YES;
    self.status.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightMedium];
    self.status.textAlignment = NSTextAlignmentCenter;
    self.status.numberOfLines = 3;
    self.status.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.status setContentCompressionResistancePriority:UILayoutPriorityRequired
                                                  forAxis:UILayoutConstraintAxisVertical];
    [self.view addSubview:self.status];

    AZControllerDeck *controls = [AZControllerDeck new];
    controls.buttons = [NSMutableDictionary new];
    controls.opaque = NO;
    controls.backgroundColor = UIColor.clearColor;
    controls.contentMode = UIViewContentModeRedraw;
    controls.translatesAutoresizingMaskIntoConstraints = YES;
    self.controls = controls;
    controls.multipleTouchEnabled = YES;
    [self.view addSubview:controls];

    self.circlePad = [AZCirclePad new];
    self.circlePad.backgroundColor = UIColor.clearColor;
    self.circlePad.opaque = NO;
    self.circlePad.userInteractionEnabled = YES;
    self.circlePad.multipleTouchEnabled = NO;
    self.circlePad.exclusiveTouch = NO;
    self.circlePad.accessibilityLabel = @"Circle Pad";
    controls.stick = self.circlePad;
    [controls addSubview:self.circlePad];

    NSArray<NSString *> *labels = @[@"↑", @"↓", @"←", @"→", @"A", @"B", @"X", @"Y",
        @"L", @"R", @"ZL", @"ZR", @"Start", @"Select"];
    NSArray<NSNumber *> *ids = @[@(RETRO_DEVICE_ID_JOYPAD_UP), @(RETRO_DEVICE_ID_JOYPAD_DOWN),
        @(RETRO_DEVICE_ID_JOYPAD_LEFT), @(RETRO_DEVICE_ID_JOYPAD_RIGHT),
        @(RETRO_DEVICE_ID_JOYPAD_A), @(RETRO_DEVICE_ID_JOYPAD_B),
        @(RETRO_DEVICE_ID_JOYPAD_X), @(RETRO_DEVICE_ID_JOYPAD_Y),
        @(RETRO_DEVICE_ID_JOYPAD_L), @(RETRO_DEVICE_ID_JOYPAD_R),
        @(RETRO_DEVICE_ID_JOYPAD_L2), @(RETRO_DEVICE_ID_JOYPAD_R2),
        @(RETRO_DEVICE_ID_JOYPAD_START), @(RETRO_DEVICE_ID_JOYPAD_SELECT)];
    NSArray<UIColor *> *faceColors = @[
        [UIColor colorWithRed:0.99 green:0.48 blue:0.44 alpha:1],
        [UIColor colorWithRed:0.99 green:0.82 blue:0.45 alpha:1],
        [UIColor colorWithRed:0.47 green:0.74 blue:0.99 alpha:1],
        [UIColor colorWithRed:0.47 green:0.87 blue:0.61 alpha:1]];
    for (NSUInteger i = 0; i < labels.count; ++i) {
        AZPadButton *button = [[AZPadButton alloc] initWithFrame:CGRectZero];
        button.tag = ids[i].integerValue;
        button.position = i;
        button.opaque = NO;
        button.contentMode = UIViewContentModeRedraw;
        button.backgroundColor = UIColor.clearColor;
        button.accent = (i >= 4 && i < 8) ? faceColors[i-4] : AZBlue();
        button.tintColor = UIColor.whiteColor;
        button.accessibilityLabel = labels[i];
        if (i < 4) {
            NSArray<NSString *> *arrows = @[@"up", @"down", @"left", @"right"];
            NSString *name = [@"chevron." stringByAppendingString:arrows[i]];
            UIImageSymbolConfiguration *config = [UIImageSymbolConfiguration configurationWithPointSize:12 weight:UIImageSymbolWeightBold];
            [button setImage:[UIImage systemImageNamed:name withConfiguration:config] forState:UIControlStateNormal];
            button.accessibilityLabel = [@"D-pad " stringByAppendingString:arrows[i]];
        } else {
            [button setTitle:labels[i] forState:UIControlStateNormal];
            [button setTitleColor:i < 8 ? button.accent : UIColor.whiteColor forState:UIControlStateNormal];
            [button setTitleColor:UIColor.whiteColor forState:UIControlStateHighlighted];
        }
        button.titleLabel.adjustsFontSizeToFitWidth = YES;
        button.titleLabel.minimumScaleFactor = 0.72;
        button.exclusiveTouch = NO;
        [button setHighlighted:NO];
        [button addTarget:self action:@selector(press:) forControlEvents:UIControlEventTouchDown];
        [button addTarget:self action:@selector(release:)
         forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];
        controls.buttons[ids[i]] = button;
        [controls addSubview:button];
    }

    self.compactToolbar = [UIView new];
    self.compactToolbar.backgroundColor = AZNavy();
    self.compactToolbar.hidden = YES;
    [self.view addSubview:self.compactToolbar];
    self.compactBack = [self compactButton:nil symbol:@"chevron.left" action:@selector(compactBackPressed) label:@"Back to library"];
    self.compactDisplay = [self compactButton:nil symbol:@"rectangle.on.rectangle" action:@selector(showDisplayOptions) label:@"Display Options"];
    self.compactStates = [self compactButton:@"States" symbol:nil action:@selector(showStateSlots) label:@"Save states"];
    self.compactSettings = [self compactButton:nil symbol:@"gearshape" action:@selector(showSettings) label:@"Session settings"];
    self.compactStop = [self compactButton:@"Stop" symbol:nil action:@selector(stopGame) label:@"Stop game"];
    [self.compactStop setTitleColor:UIColor.systemRedColor forState:UIControlStateNormal];
    [self.view bringSubviewToFront:self.status];
    // Loading-only bottom panel. Keep the gameplay geometry unchanged.
    self.shaderProgressPanel = [UIView new];
    self.shaderProgressPanel.backgroundColor = AZPanel();
    self.shaderProgressPanel.layer.cornerRadius = 12;
    self.shaderProgressPanel.hidden = YES;
    self.shaderProgressPanel.userInteractionEnabled = NO;
    self.shaderProgressPanel.translatesAutoresizingMaskIntoConstraints = NO;
    self.shaderProgressLabel = MakeLabel(@"Preparing cached shaders…", 13);
    self.shaderProgressLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    self.shaderProgressLabel.adjustsFontForContentSizeCategory = YES;
    self.shaderProgressLabel.numberOfLines = 0;
    self.shaderProgressLabel.textAlignment = NSTextAlignmentCenter;
    self.shaderProgressLabel.translatesAutoresizingMaskIntoConstraints = NO;
    self.shaderProgress = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    self.shaderProgress.progressTintColor = AZBlue();
    self.shaderProgress.trackTintColor = [UIColor.whiteColor colorWithAlphaComponent:0.18];
    self.shaderProgress.accessibilityLabel = @"Shader precompilation progress";
    self.shaderProgress.translatesAutoresizingMaskIntoConstraints = NO;
    [self.shaderProgressPanel addSubview:self.shaderProgressLabel];
    [self.shaderProgressPanel addSubview:self.shaderProgress];
    [self.view addSubview:self.shaderProgressPanel];
    UILayoutGuide *loadingSafe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [self.shaderProgressPanel.leadingAnchor constraintEqualToAnchor:loadingSafe.leadingAnchor constant:16],
        [self.shaderProgressPanel.trailingAnchor constraintEqualToAnchor:loadingSafe.trailingAnchor constant:-16],
        [self.shaderProgressPanel.bottomAnchor constraintEqualToAnchor:loadingSafe.bottomAnchor constant:-12],
        [self.shaderProgressLabel.topAnchor constraintEqualToAnchor:self.shaderProgressPanel.topAnchor constant:10],
        [self.shaderProgressLabel.leadingAnchor constraintEqualToAnchor:self.shaderProgressPanel.leadingAnchor constant:12],
        [self.shaderProgressLabel.trailingAnchor constraintEqualToAnchor:self.shaderProgressPanel.trailingAnchor constant:-12],
        [self.shaderProgress.topAnchor constraintEqualToAnchor:self.shaderProgressLabel.bottomAnchor constant:8],
        [self.shaderProgress.leadingAnchor constraintEqualToAnchor:self.shaderProgressPanel.leadingAnchor constant:12],
        [self.shaderProgress.trailingAnchor constraintEqualToAnchor:self.shaderProgressPanel.trailingAnchor constant:-12],
        [self.shaderProgress.heightAnchor constraintEqualToConstant:6],
        [self.shaderProgress.bottomAnchor constraintEqualToAnchor:self.shaderProgressPanel.bottomAnchor constant:-12]
    ]];
    [self refreshControllerVisibility];
}

- (UIButton *)compactButton:(NSString *)title symbol:(NSString *)symbol action:(SEL)action label:(NSString *)label {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    button.tintColor = UIColor.whiteColor;
    button.titleLabel.font = [UIFont systemFontOfSize:13 weight:UIFontWeightSemibold];
    if (title) [button setTitle:title forState:UIControlStateNormal];
    if (symbol) [button setImage:[UIImage systemImageNamed:symbol] forState:UIControlStateNormal];
    button.accessibilityLabel = label;
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    [self.compactToolbar addSubview:button];
    return button;
}

- (void)compactBackPressed {
    // Back and Stop must share the same teardown path. Detaching a live Metal
    // layer during a pending acquire/present can strand the old GPU session.
    [self stopGame];
}

- (void)updateCompactNavigation:(BOOL)landscape {
    if (self.navigationController.topViewController != self) return;
    if (self.navigationController.navigationBarHidden != landscape)
        [self.navigationController setNavigationBarHidden:landscape animated:NO];
    self.compactToolbar.hidden = !landscape;
}

- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    self.leavingNavigation = NO;
    // Disable both the edge and the newer full-content back pan.
    [(AZNavigationController *)self.navigationController lockGameplayGestures];
    [self setNeedsUpdateOfScreenEdgesDeferringSystemGestures];
    [self setNeedsUpdateOfHomeIndicatorAutoHidden];
    [self updateCompactNavigation:self.view.bounds.size.width > self.view.bounds.size.height];
}

- (void)screenshotTaken:(NSNotification *)note {
    [self.host recordFrontendEvent:@"SCREENSHOT captured by iOS"];
    // Capture itself does not require a core restart, forced drawable resize,
    // pause, or JIT halt. Preserve the running session.
}

- (void)refreshControllerVisibility {
    BOOL connected = NO;
    for (GCController *controller in GCController.controllers) {
        if (controller.extendedGamepad) { connected = YES; break; }
    }
    connected = connected && [AZValue(@"AzaharHideControls",self.game) isEqual:@"on"];
    if (connected != self.controls.hidden) {
        for (AZPadButton *button in self.controls.buttons.allValues) {
            [self.host setButton:(unsigned)button.tag pressed:NO];
            [button setHighlighted:NO];
        }
        [self.circlePad centerStick];
        self.controls.hidden = connected;
        self.controls.userInteractionEnabled = !connected;
    }
    [self.view setNeedsLayout];
}

- (void)controllerChanged:(NSNotification *)note {
    if (!NSThread.isMainThread) {
        dispatch_async(dispatch_get_main_queue(), ^{ [self refreshControllerVisibility]; });
        return;
    }
    [self refreshControllerVisibility];
}

- (void)viewWillTransitionToSize:(CGSize)size
       withTransitionCoordinator:(id<UIViewControllerTransitionCoordinator>)coordinator {
    [self.host setPointerX:0 y:0 pressed:NO];
    for (AZPadButton *button in self.controls.buttons.allValues) {
        [self.host setButton:(unsigned)button.tag pressed:NO];
        [button setHighlighted:NO];
    }
    [self.circlePad centerStick];
    [super viewWillTransitionToSize:size withTransitionCoordinator:coordinator];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    BOOL landscape = self.view.bounds.size.width > self.view.bounds.size.height;
    [self updateCompactNavigation:landscape];
    CGRect area = self.view.safeAreaLayoutGuide.layoutFrame;
    if (!landscape) area = CGRectInset(area, 8, 4);
    CGFloat w = MAX(0, area.size.width), h = MAX(0, area.size.height);
    BOOL showControls = !self.controls.hidden;
    self.controls.landscape = landscape;
    self.controls.alpha = landscape ? [AZValue(@"AzaharControlOpacity",self.game) doubleValue]/100.0 : 1;
    self.status.numberOfLines = landscape ? 1 : 2;
    self.status.adjustsFontSizeToFitWidth = YES;
    self.status.minimumScaleFactor = .78;
    self.status.clipsToBounds = YES;
    self.status.font = [UIFont systemFontOfSize:landscape ? 12 : 13 weight:UIFontWeightMedium];
    self.screen.layer.cornerRadius = landscape ? 0 : 10;
    if (landscape) {
        // Single 36-point row, no ROM filename, navigation prompt, or bottom strip.
        const CGFloat bar = MIN(36, h);
        self.compactToolbar.frame = CGRectMake(area.origin.x, area.origin.y, w, bar);
        self.compactBack.frame = CGRectMake(0, 0, 44, bar);
        self.compactDisplay.frame = CGRectMake(44, 0, 44, bar);
        self.compactStates.frame = CGRectMake(88, 0, 58, bar);
        self.compactSettings.frame = CGRectMake(MAX(0,w-44), 0, 44, bar);
        self.compactStop.frame = CGRectMake(MAX(0,w-100), 0, 56, bar);
        self.status.frame = CGRectMake(area.origin.x+150, area.origin.y,
                                      MAX(0,w-254), bar);
        self.status.textAlignment = NSTextAlignmentCenter;
        area.origin.y += bar;
        area.size.height = MAX(0,h-bar);
        h = area.size.height;
    } else {
        self.status.textAlignment = NSTextAlignmentCenter;
    }
    CGFloat statusHeight = landscape ? 0 : 42;
    CGFloat contentHeight = MAX(0, h-statusHeight-(landscape ? 0 : 4));
    CGRect screen = CGRectMake(area.origin.x, area.origin.y, w, contentHeight);
    if (showControls && landscape) {
        // Overlay controls rather than sacrificing the game screen's width.
        self.controls.frame = CGRectMake(area.origin.x, area.origin.y, w, contentHeight);
    } else if (showControls) {
        CGFloat deckHeight = MIN(190, contentHeight*0.44);
        screen.size.height = MAX(0,contentHeight-deckHeight-4);
        self.controls.frame = CGRectMake(area.origin.x, area.origin.y+screen.size.height+4,
                                         w, deckHeight);
    }
    self.screen.frame = screen;
    if (!landscape) self.status.frame = CGRectMake(area.origin.x, area.origin.y+contentHeight+4, w, statusHeight);
    [self updateDisplayGeometry];
    [self.controls setNeedsLayout];
}

- (void)updateDisplayGeometry {
    NSMutableDictionary *options = [AZLaunchOptions(self.game) mutableCopy];
    NSDictionary *launch = self.host.launchOptions;
    for (NSString *key in @[@"citra_layout_option", @"citra_swap_screen"]) {
        if (launch[key]) options[key] = launch[key];
    }
    BOOL landscape = self.view.bounds.size.width > self.view.bounds.size.height;
    [self.screen configureLandscape:landscape options:options];
    // Reserve the lower display before the first frame. Both presenters use
    // the same normalized source dimensions in the default two-screen layout.
    const auto screens = AZMakeDisplayGeometry(CGSizeMake(400,480),self.screen.bounds.size,landscape,options);
    self.controls.cornerOrigin = screens.count == 2 && [options[@"AzaharLandscapeLayout"] isEqual:@"corner"]
        ? screens.destination[1].origin : CGPointZero;
    [self.controls setNeedsLayout];
    // Update layer bounds and physical pixel size before publishing geometry.
    [self.screen layoutIfNeeded];
    CGFloat scale = self.view.window ? self.view.window.screen.scale : UIScreen.mainScreen.scale;
    CGSize size = self.screen.bounds.size;
    [self.host setDisplaySize:CGSizeMake(std::lround(size.width*scale),std::lround(size.height*scale))
                    landscape:landscape options:options];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [(AZNavigationController *)self.navigationController lockGameplayGestures];
    [self refreshControllerVisibility];
    [self startInitialSessionIfReady];
    [self maybeStartRestart];
    [self refreshInput];
}

- (void)startInitialSessionIfReady {
    if (self.started || self.leavingGame || !self.viewIfLoaded.window ||
        self.navigationController.topViewController != self ||
        UIApplication.sharedApplication.applicationState != UIApplicationStateActive) return;
    self.started = YES;
    [self startSessionWithOptions:AZLaunchOptions(self.game)];
}

- (void)startSessionWithOptions:(NSDictionary<NSString *, NSString *> *)options {
    [self.screen resetPresentation];
    self.status.text = @"Opening emulator session…";
    self.shaderProgressPanel.hidden = YES;
    self.shaderProgress.progress = 0;
    self.host = [AzaharEmulator new];
    self.host.delegate = self;
    self.circlePad.host = self.host;
    self.screen.host = self.host;
    if ([options[@"citra_graphics_api"] isEqual:@"Vulkan"] &&
        ([options[@"AzaharPresentation"] isEqual:@"metal"] ||
         [options[@"AzaharPresentation"] isEqual:@"metal_split"] ||
         [options[@"AzaharPresentation"] isEqual:@"metal_sync"]))
        self.host.metalLayer = [self.screen prepareMetal];
    [self.view setNeedsLayout];
    [self.view layoutIfNeeded];
    [self updateDisplayGeometry];
    NSError *error = nil;
    if (![self.host startGameAtURL:self.game options:options error:&error]) {
        self.host = nil;
        [self azaharEmulatorDidFail:error.localizedDescription ?: @"Unable to load Azahar."];
    } else {
        [self updateDisplayGeometry];
        [self refreshInput];
    }
}

- (void)refreshInput {
    // Audio interruptions affect sound only; a missing interruption-ended
    // notification must never hold the guest paused after a system gesture.
    BOOL enabled = !self.leavingGame && !self.overlayOpen && !self.stateWorking && !self.settingsOpen && !self.restartPending && self.viewIfLoaded.window &&
        self.navigationController.topViewController == self &&
        UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
    [self.host setPaused:!enabled];
    [self.host setInputEnabled:enabled];
    if (!enabled) [self.circlePad centerStick];
}
- (void)appInactive:(NSNotification *)note {
    [self.host recordFrontendEvent:@"LIFECYCLE app inactive"];
    [self.host setPaused:YES];
    [self.host setInputEnabled:NO];
    [self.circlePad centerStick];
}
- (void)appActive:(NSNotification *)note {
    [self.host recordFrontendEvent:@"LIFECYCLE app active"];
    self.audioInterrupted = NO;
    [self.host setAudioInterrupted:NO];
    [self.host refreshAudioRoute];
    [self refreshControllerVisibility];
    [self startInitialSessionIfReady];
    [self maybeStartRestart];
    [self refreshInput];
    // UIKit can deliver the notification before the final active/window state.
    dispatch_async(dispatch_get_main_queue(), ^{
        [self startInitialSessionIfReady];
        [self maybeStartRestart];
        [self refreshInput];
    });
}
- (void)audioInterrupted:(NSNotification *)note {
    if (!NSThread.isMainThread) {
        dispatch_async(dispatch_get_main_queue(), ^{ [self audioInterrupted:note]; });
        return;
    }
    self.audioInterrupted = [note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] == AVAudioSessionInterruptionTypeBegan;
    [self.host recordFrontendEvent:self.audioInterrupted ? @"LIFECYCLE audio interrupted" : @"LIFECYCLE audio interruption ended"];
    [self.host setAudioInterrupted:self.audioInterrupted];
}
- (void)audioReset:(NSNotification *)note { [self.host refreshAudioRoute]; }
- (void)dealloc { [NSNotificationCenter.defaultCenter removeObserver:self]; }

- (void)showDisplayOptions {
    if (self.overlayOpen || self.leavingGame || self.restartPending || self.settingsOpen) return;
    self.settingsOpen = YES;
    self.settingsSnapshot = AZLaunchOptions(self.game);
    [self refreshInput];
    AZDisplayMenu *menu = [[AZDisplayMenu alloc] initWithStyle:UITableViewStyleInsetGrouped];
    menu.game = self.game;
    menu.title = @"Display Options";
    __weak AzaharGameViewController *weakSelf = self;
    menu.changed = ^{
        [weakSelf refreshControllerVisibility];
        [weakSelf.view setNeedsLayout];
        [weakSelf updateDisplayGeometry];
    };
    menu.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
        initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(closeSettings)];
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:menu];
    nav.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    [self presentViewController:nav animated:YES completion:nil];
    nav.presentationController.delegate = self;
}

- (void)showSettings {
    if (self.overlayOpen || self.leavingGame || self.restartPending || self.settingsOpen) return;
    self.settingsSnapshot = AZLaunchOptions(self.game);
    self.settingsOpen = YES;
    [self refreshInput];
    AZSettings *settings = [[AZSettings alloc] initForGame:NO];
    settings.title = @"Settings";
    settings.restartOnClose = YES;
    settings.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc]
        initWithTitle:@"Game Settings" style:UIBarButtonItemStylePlain target:self action:@selector(showCurrentProfile)];
    settings.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
        initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(closeSettings)];
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:settings];
    nav.overrideUserInterfaceStyle = UIUserInterfaceStyleDark;
    [self presentViewController:nav animated:YES completion:nil];
    nav.presentationController.delegate = self;
}
- (void)showCurrentProfile {
    AZSettings *profile = [[AZSettings alloc] initForGame:YES];
    profile.game = self.game;
    profile.games = @[self.game];
    profile.restartOnClose = YES;
    profile.title = @"Current game";
    UINavigationController *nav = (UINavigationController *)self.presentedViewController;
    [nav pushViewController:profile animated:YES];
}
- (void)maybeStartRestart {
    if (!self.restartPending || self.host || self.settingsOpen ||
        !self.viewIfLoaded.window || self.navigationController.topViewController != self ||
        UIApplication.sharedApplication.applicationState != UIApplicationStateActive) return;
    NSDictionary *options = self.pendingOptions ?: AZLaunchOptions(self.game);
    self.pendingOptions = nil;
    self.restartPending = NO;
    [self startSessionWithOptions:options];
}

- (void)restartWithOptions:(NSDictionary<NSString *, NSString *> *)options {
    self.pendingOptions = options;
    self.restartPending = YES;
    self.status.text = @"Applying settings… waiting for previous game to stop.";
    [self refreshInput];
    AzaharEmulator *old = self.host;
    [old stop];
    if (!old) { [self maybeStartRestart]; return; }
    __weak AzaharGameViewController *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        AzaharGameViewController *strongSelf = weakSelf;
        if (strongSelf.restartPending && strongSelf.host == old)
            strongSelf.status.text = @"Previous session has not stopped. Use Stop to return to the library; force-close if it remains stuck.";
    });
}

- (void)azaharEmulatorDidRequestShutdown:(AzaharEmulator *)emulator {
    // A normal guest shutdown follows the same safe asynchronous navigation
    // as Stop. Do not override a user-initiated restart or a different session.
    if (self.host != emulator || self.leavingGame || self.restartPending) return;
    [self finishStop];
}

- (void)azaharEmulatorDidFinish:(AzaharEmulator *)emulator {
    if (self.host != emulator) return;
    emulator.delegate = nil;
    self.host = nil;
    self.circlePad.host = nil;
    self.screen.host = nil;
    self.overlayOpen = NO;
    self.stateWorking = NO;
    if (self.leavingGame) {
        if (self.navigationController.topViewController == self)
            [self.navigationController popViewControllerAnimated:YES];
        return;
    }
    [self maybeStartRestart];
}

- (void)settingsClosed {
    if (!self.settingsOpen) return;
    self.settingsOpen = NO;
    NSDictionary *after = AZLaunchOptions(self.game);
    BOOL changed = self.settingsSnapshot && AZLaunchOptionsRequireRestart(self.settingsSnapshot, after);
    self.settingsSnapshot = nil;
    [self refreshControllerVisibility];
    [self updateDisplayGeometry];
    [self refreshInput];
    if (changed && self.host) {
        // Core options are immutable for a running session. Do not tear down and
        // immediately recreate Dynarmic/graphics while dismissing UIKit settings.
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Settings saved"
            message:@"Your current game will keep its existing configuration. New settings apply when you open the game again. Save your progress before stopping."
            preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"Continue playing" style:UIAlertActionStyleCancel handler:nil]];
        __weak AzaharGameViewController *weakSelf = self;
        [alert addAction:[UIAlertAction actionWithTitle:@"Stop and return to library" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *action) { [weakSelf finishStop]; }]];
        [self presentViewController:alert animated:YES completion:nil];
    }
}
- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
    [self settingsClosed];
}
- (void)closeSettings {
    [self dismissViewControllerAnimated:YES completion:^{ [self settingsClosed]; }];
}

- (void)finishOverlay {
    self.overlayOpen = NO;
    [self refreshInput];
}

- (void)showStateSlots {
    if (self.overlayOpen || self.settingsOpen || self.leavingGame || self.restartPending ||
        self.presentedViewController || self.stateWorking) return;
    if (!self.host.stateSlotsReady) {
        self.status.text = @"States need a running, supported game.";
        return;
    }
    self.overlayOpen = YES;
    [self refreshInput];
    UIAlertController *slots = [UIAlertController alertControllerWithTitle:@"Save states"
        message:@"These slots work with this game revision and app build. Keep using in-game saves for updates."
        preferredStyle:UIAlertControllerStyleActionSheet];
    for (NSUInteger slot = 1; slot <= 3; slot++) {
        NSDate *date = [self.host stateDateInSlot:slot];
        NSString *when = date ? [NSDateFormatter localizedStringFromDate:date
            dateStyle:NSDateFormatterShortStyle timeStyle:NSDateFormatterShortStyle] : @"Empty";
        NSString *title = [NSString stringWithFormat:@"Slot %lu  ·  %@", (unsigned long)slot, when];
        [slots addAction:[UIAlertAction actionWithTitle:title style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *a) {
                if (date) [self showStateActions:slot];
                else [self runState:AZStateSave slot:slot];
            }]];
    }
    [slots addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
        handler:^(UIAlertAction *a) { [self finishOverlay]; }]];
    slots.popoverPresentationController.sourceView = self.view;
    slots.popoverPresentationController.sourceRect = CGRectMake(CGRectGetMidX(self.view.bounds), 0, 1, 1);
    [self presentViewController:slots animated:YES completion:nil];
}

- (void)showStateActions:(NSUInteger)slot {
    UIAlertController *menu = [UIAlertController alertControllerWithTitle:
        [NSString stringWithFormat:@"Slot %lu", (unsigned long)slot]
        message:@"Loading replaces your current progress. Saving replaces this slot."
        preferredStyle:UIAlertControllerStyleAlert];
    [menu addAction:[UIAlertAction actionWithTitle:@"Load state" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *a) { [self runState:AZStateLoad slot:slot]; }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Overwrite state" style:UIAlertActionStyleDestructive
        handler:^(UIAlertAction *a) { [self runState:AZStateSave slot:slot]; }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Delete state" style:UIAlertActionStyleDestructive
        handler:^(UIAlertAction *a) {
            UIAlertController *check = [UIAlertController alertControllerWithTitle:@"Delete this state?"
                message:@"Your in-game saves will stay on this iPhone." preferredStyle:UIAlertControllerStyleAlert];
            [check addAction:[UIAlertAction actionWithTitle:@"Delete" style:UIAlertActionStyleDestructive
                handler:^(UIAlertAction *x) { [self runState:AZStateDelete slot:slot]; }]];
            [check addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                handler:^(UIAlertAction *x) { [self finishOverlay]; }]];
            [self presentViewController:check animated:YES completion:nil];
        }]];
    [menu addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
        handler:^(UIAlertAction *a) { [self finishOverlay]; }]];
    [self presentViewController:menu animated:YES completion:nil];
}

- (void)runState:(AZStateAction)action slot:(NSUInteger)slot {
    if (!self.host || self.leavingGame) { [self finishOverlay]; return; }
    self.stateWorking = YES;
    self.status.text = action == AZStateLoad ? @"Restoring state…" :
        action == AZStateSave ? @"Saving state…" : @"Removing state…";
    __weak AzaharGameViewController *weakSelf = self;
    __weak AzaharEmulator *session = self.host;
    [self.host performState:action slot:slot completion:^(BOOL ok, NSString *message) {
        AzaharGameViewController *owner = weakSelf;
        if (!owner || owner.leavingGame || owner.host != session) return;
        owner.stateWorking = NO;
        owner.status.text = message;
        if (owner.presentedViewController) return;
        if (ok || !owner.viewIfLoaded.window) {
            [owner finishOverlay];
            return;
        }
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"State unavailable"
            message:message preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *item) { [owner finishOverlay]; }]];
        [owner presentViewController:alert animated:YES completion:nil];
    }];
}

- (void)stopGame {
    if (self.leavingGame || self.presentedViewController) return;
    if (!self.host) { [self finishStop]; return; }
    self.overlayOpen = YES;
    [self refreshInput];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Stop this game?"
        message:@"You’ll return to the library and lose any unsaved progress."
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Keep playing" style:UIAlertActionStyleCancel
        handler:^(UIAlertAction *a) { if (!self.stateWorking) [self finishOverlay]; }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Stop game" style:UIAlertActionStyleDestructive
        handler:^(UIAlertAction *a) { [self finishStop]; }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)finishStop {
    if (self.leavingGame) return;
    self.restartPending = NO;
    self.pendingOptions = nil;
    self.leavingGame = YES;
    self.shaderProgressPanel.hidden = YES;
    self.status.text = @"Closing game…";
    [self.host stop];
    [self.circlePad centerStick];
    if (self.presentedViewController) [self dismissViewControllerAnimated:NO completion:nil];
    // Normal completion returns immediately via DidFinish. If the driver is
    // blocked, the owner still retains its layer and the single-session gate.
    __weak AzaharGameViewController *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, self.host ? 2 * NSEC_PER_SEC : 0),
                   dispatch_get_main_queue(), ^{
        AzaharGameViewController *owner = weakSelf;
        if (!owner || !owner.leavingGame || owner.navigationController.topViewController != owner) return;
        [owner.host recordFrontendEvent:@"STOP27 returning to library during cleanup"];
        [owner.navigationController popViewControllerAnimated:YES];
    });
}

- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    if (!self.leavingGame) [self.host setPaused:YES];
    [self.host setInputEnabled:NO];
    [self.circlePad centerStick];
    self.leavingNavigation = self.isMovingFromParentViewController || self.navigationController.isBeingDismissed;
    if (self.leavingNavigation) [self.navigationController setNavigationBarHidden:NO animated:NO];
    // Do not call stop here: UIKit can cancel an interactive disappearance.
}

- (void)viewDidDisappear:(BOOL)animated {
    [super viewDidDisappear:animated];
    if (!self.leavingNavigation && self.parentViewController) return;
    [self.navigationController setNavigationBarHidden:NO animated:NO];
    self.restartPending = NO;
    self.pendingOptions = nil;
    self.host.delegate = nil;
    [self.host stop];
}

- (void)press:(UIButton *)button {
    if (self.controls.hidden) return;
    [self.host setButton:(unsigned)button.tag pressed:YES];
}

- (void)release:(UIButton *)button {
    [self.host setButton:(unsigned)button.tag pressed:NO];
}

- (void)azaharEmulatorDidRenderImage:(UIImage *)image {
    if (self.leavingGame || self.restartPending) return;
    self.shaderProgressPanel.hidden = YES;
    self.previousOptions = nil;
    [self.screen displayFrame:image];
    // FPS callback updates the status once per second.
}

- (void)azaharEmulatorDidPresentMetalFrameWidth:(unsigned)width height:(unsigned)height {
    if (self.leavingGame || self.restartPending) return;
    self.shaderProgressPanel.hidden = YES;
    [self.screen displayMetalWidth:width height:height];
}

- (void)azaharEmulator:(AzaharEmulator *)emulator didPrecompilePipelines:(NSUInteger)completed total:(NSUInteger)total {
    if (emulator != self.host || self.leavingGame || self.restartPending) return;
    self.shaderProgressPanel.hidden = NO;
    [self.view bringSubviewToFront:self.shaderProgressPanel];
    float fraction = total ? (float)completed / (float)total : 0;
    [self.shaderProgress setProgress:fraction animated:NO];
    self.shaderProgressLabel.text = total ? [NSString stringWithFormat:@"Precompiling shaders · %lu/%lu pipelines · %.0f%%",
        (unsigned long)completed, (unsigned long)total, fraction*100] : @"Reading cached shaders…";
}

- (void)azaharEmulatorDidChangeJITStatus:(NSString *)status {
    if (self.leavingGame || self.restartPending || self.overlayOpen) return;
    if ([status isEqual:@"cached shader preparation finished"] || [status hasPrefix:@"6/7 "] || [status containsString:@"retrying with Software"]) {
        self.shaderProgressPanel.hidden = YES;
    }
    self.status.text = status;
    self.navigationItem.prompt = nil;
}

- (void)azaharEmulatorDidMeasureFPS:(double)fps jitActive:(BOOL)jitActive {
    if (self.leavingGame || self.restartPending) return;
    if (self.overlayOpen || self.settingsOpen) return;
    NSString *mode = jitActive ? @"JIT" : [AzaharEmulator sessionJITStatus];
    if ([mode isEqual:@"JIT is inactive"]) mode = @"FastInterp";
    self.status.text = [NSString stringWithFormat:@"%.1f FPS  ·  %@  ·  %@",
                        fps, mode, self.host.launchOptions[@"citra_graphics_api"] ?: @"Software"];
}

- (void)azaharEmulatorDidFail:(NSString *)message {
    if (self.leavingGame || self.restartPending) return;
    self.shaderProgressPanel.hidden = YES;
    BOOL gpuHalted = [message hasPrefix:@"GPU session halted"];
    if (self.presentedViewController) return;
    self.status.text = gpuHalted ? @"GPU halted; reopen AzaharFE" : @"Emulation failed";
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Azahar"
        message:message preferredStyle:UIAlertControllerStyleAlert];
    if (self.previousOptions && !gpuHalted) {
        NSDictionary *previous = self.previousOptions;
        [alert addAction:[UIAlertAction actionWithTitle:@"Retry previous session settings" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            self.previousOptions = nil;
            [self restartWithOptions:previous];
        }]];
        alert.message = [message stringByAppendingString:@"\nRetry uses the previous configuration for this session only; saved preferences stay unchanged."];
    }
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault
        handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

@end

typedef NS_ENUM(NSInteger, AZSaveTransferMode) {
    AZSaveTransferNone, AZSaveTransferImport, AZSaveTransferExport
};

@interface AzaharLibraryViewController : UITableViewController <UIDocumentPickerDelegate>
@property (nonatomic, copy) NSArray<NSURL *> *games;
@property (nonatomic, copy) void (^libraryChanged)(NSArray<NSURL *> *);
@property (nonatomic, copy) void (^gameSelected)(NSURL *);
@property (nonatomic) AZSaveTransferMode saveTransferMode;
@property (nonatomic) BOOL saveTransferBusy;
- (void)importGame;
- (void)refreshGames;
@end

@implementation AzaharLibraryViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.tableView.backgroundColor = AZNavy();
    self.tableView.separatorColor = [AZBlue() colorWithAlphaComponent:0.18];
    // Keep transfer controls visible even when the ROM library is empty.
    UIView *header = [[UIView alloc] initWithFrame:CGRectMake(0,0,MAX(1,self.tableView.bounds.size.width),64)];
    UIStackView *buttons = [UIStackView new];
    buttons.axis = UILayoutConstraintAxisHorizontal;
    buttons.tag = 701;
    buttons.distribution = UIStackViewDistributionFillEqually;
    buttons.spacing = 12;
    buttons.translatesAutoresizingMaskIntoConstraints = NO;
    [header addSubview:buttons];
    for (NSString *title in @[@"Import Saves", @"Export Saves"]) {
        UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
        [button setTitle:title forState:UIControlStateNormal];
        [button setTitleColor:AZBlue() forState:UIControlStateNormal];
        button.backgroundColor = AZPanel();
        button.layer.cornerRadius = 10;
        button.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline];
        button.titleLabel.adjustsFontForContentSizeCategory = YES;
        button.titleLabel.adjustsFontSizeToFitWidth = YES;
        button.titleLabel.minimumScaleFactor = 0.75;
        button.contentEdgeInsets = UIEdgeInsetsMake(8,8,8,8);
        [button addTarget:self action:[title hasPrefix:@"Import"] ? @selector(importSaves) :
            @selector(exportSaves) forControlEvents:UIControlEventTouchUpInside];
        [buttons addArrangedSubview:button];
    }
    [NSLayoutConstraint activateConstraints:@[
        [buttons.leadingAnchor constraintEqualToAnchor:header.leadingAnchor constant:18],
        [buttons.trailingAnchor constraintEqualToAnchor:header.trailingAnchor constant:-18],
        [buttons.topAnchor constraintEqualToAnchor:header.topAnchor constant:6],
        [buttons.bottomAnchor constraintEqualToAnchor:header.bottomAnchor constant:-6]
    ]];
    self.tableView.tableHeaderView = header;
    [self refreshGames];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self refreshGames];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    UIView *header = self.tableView.tableHeaderView;
    const CGFloat width = self.tableView.bounds.size.width;
    UIStackView *stack = (UIStackView *)[header viewWithTag:701];
    CGFloat line = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline].lineHeight;
    BOOL vertical = width < 352 || line > 23;
    stack.axis = vertical ? UILayoutConstraintAxisVertical : UILayoutConstraintAxisHorizontal;
    CGFloat height = MAX(52,ceil(line)+18)*(vertical ? 2 : 1) + (vertical ? 24 : 12);
    if (header && width > 0 && (ABS(header.frame.size.width - width) > 0.5 ||
        ABS(header.frame.size.height - height) > 0.5)) {
        CGRect frame = header.frame;
        frame.size = CGSizeMake(width,height);
        header.frame = frame;
        self.tableView.tableHeaderView = header;
    }
}

- (void)refreshGames {
    NSArray<NSURL *> *files = [NSFileManager.defaultManager
        contentsOfDirectoryAtURL:GamesDirectory() includingPropertiesForKeys:nil
        options:NSDirectoryEnumerationSkipsHiddenFiles error:NULL] ?: @[];
    NSPredicate *allowed = [NSPredicate predicateWithBlock:^BOOL(NSURL *url, NSDictionary *_) {
        return [GameExtensions() containsObject:url.pathExtension.lowercaseString];
    }];
    self.games = [[files filteredArrayUsingPredicate:allowed]
        sortedArrayUsingComparator:^NSComparisonResult(NSURL *a, NSURL *b) {
            return [a.lastPathComponent localizedCaseInsensitiveCompare:b.lastPathComponent];
        }];
    if (self.libraryChanged) self.libraryChanged(self.games);
    // A backgroundView is behind the header, which overlaps it in short layouts.
    // Use a dedicated table footer for the empty-state text instead.
    self.tableView.backgroundView = nil;
    if (self.games.count) {
        self.tableView.tableFooterView = nil;
    } else {
        UILabel *empty = MakeLabel(@"Add a game to your library.", 17);
        empty.translatesAutoresizingMaskIntoConstraints = YES;
        empty.frame = CGRectMake(0,0,MAX(1,self.tableView.bounds.size.width),88);
        empty.autoresizingMask = UIViewAutoresizingFlexibleWidth;
        self.tableView.tableFooterView = empty;
    }
    [self.tableView reloadData];
}

- (void)showTransferMessage:(NSString *)title message:(NSString *)message {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self.navigationController presentViewController:alert animated:YES completion:nil];
}

- (BOOL)canTransferSaves {
    if (self.saveTransferBusy || self.saveTransferMode != AZSaveTransferNone) return NO;
    if ([AzaharEmulator hasActiveSession]) {
        [self showTransferMessage:@"Game still running or stopping"
            message:@"Stop the game completely before importing or exporting saves."];
        return NO;
    }
    return YES;
}

- (void)pickSaveFolder:(AZSaveTransferMode)mode {
    if (![self canTransferSaves]) return;
    self.saveTransferMode = mode;
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
        initForOpeningContentTypes:@[UTTypeFolder] asCopy:NO];
    picker.delegate = self;
    picker.allowsMultipleSelection = NO;
    [self.navigationController presentViewController:picker animated:YES completion:nil];
}

- (void)importSaves {
    if (![self canTransferSaves]) return;
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Import game saves"
        message:@"Select an exported backup, an old Saves folder, or its Azahar folder. Incoming SD card and NAND folders replace the corresponding local folders. Current saves are backed up in Save Backups first. Missing folders are left unchanged. This is for normal in-game saves, not save states."
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Choose folder" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *action) {
            [self pickSaveFolder:AZSaveTransferImport];
        }]];
    [self.navigationController presentViewController:alert animated:YES completion:nil];
}

- (void)exportSaves {
    if (![self canTransferSaves]) return;
    [self pickSaveFolder:AZSaveTransferExport];
}

- (void)transferSaves:(NSURL *)folder mode:(AZSaveTransferMode)mode {
    if ([AzaharEmulator hasActiveSession]) {
        self.saveTransferBusy = NO;
        [self showTransferMessage:@"Game still stopping" message:@"Try again once the game has stopped."];
        return;
    }
    BOOL importing = mode == AZSaveTransferImport;
    UIAlertController *progress = [UIAlertController alertControllerWithTitle:
        importing ? @"Importing saves…" : @"Exporting saves…"
        message:@"Keep AzaharFE open until the transfer finishes." preferredStyle:UIAlertControllerStyleAlert];
    progress.modalInPresentation = YES;
    [self.navigationController presentViewController:progress animated:YES completion:^{
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            BOOL scoped = [folder startAccessingSecurityScopedResource];
            NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
            NSError *coordinationError = nil;
            __block NSError *transferError = nil;
            __block NSURL *result = nil;
            if (importing) {
                [coordinator coordinateReadingItemAtURL:folder options:0 error:&coordinationError
                    byAccessor:^(NSURL *readURL) {
                        NSError *failure = nil;
                        result = AZImportSaves(readURL, AZSaveRoot(), AZSaveBackupParent(), &failure);
                        transferError = failure;
                    }];
            } else {
                [coordinator coordinateWritingItemAtURL:folder options:0 error:&coordinationError
                    byAccessor:^(NSURL *writeURL) {
                        NSError *failure = nil;
                        result = AZExportSaves(AZSaveRoot(), writeURL, &failure);
                        transferError = failure;
                    }];
            }
            if (scoped) [folder stopAccessingSecurityScopedResource];
            dispatch_async(dispatch_get_main_queue(), ^{
                self.saveTransferBusy = NO;
                NSString *title = result ? (importing ? @"Saves imported" : @"Saves exported") :
                    @"Save transfer failed";
                NSString *message = result ? (importing ?
                    [NSString stringWithFormat:@"Your previous saves are in Save Backups/%@. Launch your game normally.", result.lastPathComponent] :
                    [NSString stringWithFormat:@"Keep the folder '%@' in Files or iCloud Drive. Select it using Import Saves in the next version.", result.lastPathComponent]) :
                    (transferError ?: coordinationError).localizedDescription ?: @"Unable to access the selected folder.";
                [progress dismissViewControllerAnimated:YES completion:^{
                    [self showTransferMessage:title message:message];
                }];
            });
        });
    }];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    self.saveTransferMode = AZSaveTransferNone;
}

- (void)importGame {
    if (self.saveTransferBusy || self.saveTransferMode != AZSaveTransferNone) return;
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
        initForOpeningContentTypes:@[UTTypeItem] asCopy:YES];
    picker.delegate = self;
    picker.allowsMultipleSelection = YES;
    [self.navigationController presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller
    didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    AZSaveTransferMode mode = self.saveTransferMode;
    self.saveTransferMode = AZSaveTransferNone;
    if (mode != AZSaveTransferNone) {
        NSURL *folder = urls.firstObject;
        if (!folder) return;
        self.saveTransferBusy = YES;
        void (^start)(void) = ^{ [self transferSaves:folder mode:mode]; };
        if (controller.presentingViewController)
            [controller dismissViewControllerAnimated:YES completion:start];
        else start();
        return;
    }
    for (NSURL *url in urls) {
        if (![GameExtensions() containsObject:url.pathExtension.lowercaseString]) continue;
        BOOL scoped = [url startAccessingSecurityScopedResource];
        NSString *filename = url.lastPathComponent;
        NSURL *destination = [GamesDirectory() URLByAppendingPathComponent:filename];
        unsigned suffix = 2;
        while ([NSFileManager.defaultManager fileExistsAtPath:destination.path]) {
            NSString *candidate = [NSString stringWithFormat:@"%@ (%u).%@",
                filename.stringByDeletingPathExtension, suffix++, filename.pathExtension];
            destination = [GamesDirectory() URLByAppendingPathComponent:candidate];
        }
        NSError *error = nil;
        [NSFileManager.defaultManager copyItemAtURL:url toURL:destination error:&error];
        if (scoped) [url stopAccessingSecurityScopedResource];
        if (error) NSLog(@"Import failed: %@", error);
    }
    [self refreshGames];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return self.games.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView
        cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"Game"];
    if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle
        reuseIdentifier:@"Game"];
    NSURL *url = self.games[indexPath.row];
    cell.textLabel.text = url.lastPathComponent.stringByDeletingPathExtension;
    cell.detailTextLabel.text = url.pathExtension.uppercaseString;
    cell.backgroundColor = AZPanel();
    cell.imageView.image = CoverThumbnail(url) ?: [UIImage systemImageNamed:@"gamecontroller.fill"];
    cell.imageView.tintColor = AZBlue();
    cell.textLabel.textColor = UIColor.whiteColor;
    cell.detailTextLabel.textColor = UIColor.lightGrayColor;
    cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    if (self.saveTransferBusy || self.saveTransferMode != AZSaveTransferNone) return;
    if ([AzaharEmulator hasActiveSession]) {
        const BOOL blocked = [AzaharEmulator shutdownDelayed];
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:blocked ? @"Restart azaharFE" : @"Finishing cleanup"
            message:blocked ? @"The previous session has not released its resources. Close and reopen azaharFE before launching another game." : @"The previous game is releasing its resources. Try again in a moment."
            preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
        [self presentViewController:alert animated:YES completion:nil];
        return;
    }
    if (self.gameSelected) self.gameSelected(self.games[indexPath.row]);
    [self.navigationController pushViewController:
        [[AzaharGameViewController alloc] initWithGame:self.games[indexPath.row]]
        animated:YES];
}

- (BOOL)tableView:(UITableView *)tableView canEditRowAtIndexPath:(NSIndexPath *)indexPath {
    return ![AzaharEmulator hasActiveSession] && !self.saveTransferBusy;
}

- (void)tableView:(UITableView *)tableView commitEditingStyle:(UITableViewCellEditingStyle)style
    forRowAtIndexPath:(NSIndexPath *)indexPath {
    if (style == UITableViewCellEditingStyleDelete) {
        NSURL *url = self.games[indexPath.row];
        if ([NSFileManager.defaultManager removeItemAtURL:url error:NULL]) {
            AZForgetGame(url);
        }
        [self refreshGames];
    }
}
@end

@interface AZHome : UIViewController <UIScrollViewDelegate, UITabBarDelegate>
@property (nonatomic, strong) UIScrollView *pager;
@property (nonatomic, strong) UITabBar *tabs;
@property (nonatomic, strong) UILabel *footer;
@property (nonatomic, strong) NSArray<UIViewController *> *pages;
@property (nonatomic, strong) AzaharLibraryViewController *library;
@property (nonatomic, strong) AZSettings *profile;
@property (nonatomic, strong) AZSettings *settings;
@property (nonatomic, strong) UIBarButtonItem *addGameItem;
@property (nonatomic, strong) UIBarButtonItem *jitStatusItem;
@property (nonatomic, strong) NSTimer *jitStatusTimer;
@property (nonatomic) NSInteger page;
@property (nonatomic) CGFloat pageWidth;
@end

@implementation AZHome
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = AZNavy();
    self.navigationItem.backButtonTitle = @"Library";
    UIButton *add = [UIButton buttonWithType:UIButtonTypeSystem];
    [add setTitle:@"+ Add Game" forState:UIControlStateNormal];
    [add setTitleColor:AZNavy() forState:UIControlStateNormal];
    add.titleLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightBold];
    add.contentEdgeInsets = UIEdgeInsetsMake(8,14,8,14);
    add.backgroundColor = AZYellow(); add.layer.cornerRadius = 16;
    [add addTarget:self action:@selector(importGame) forControlEvents:UIControlEventTouchUpInside];
    self.addGameItem = [[UIBarButtonItem alloc] initWithCustomView:add];
    UILabel *jitLabel = [UILabel new];
    jitLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline];
    jitLabel.adjustsFontForContentSizeCategory = YES;
    jitLabel.textColor = AZBlue();
    jitLabel.adjustsFontSizeToFitWidth = YES;
    jitLabel.minimumScaleFactor = .74;
    jitLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [jitLabel.widthAnchor constraintLessThanOrEqualToConstant:142].active = YES;
    self.jitStatusItem = [[UIBarButtonItem alloc] initWithCustomView:jitLabel];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(jitStatusChanged:)
        name:@"AzaharSessionStatusChanged" object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(jitStatusChanged:)
        name:UIApplicationDidBecomeActiveNotification object:nil];

    self.library = [[AzaharLibraryViewController alloc] initWithStyle:UITableViewStyleInsetGrouped];
    self.profile = [[AZSettings alloc] initForGame:YES];
    self.settings = [[AZSettings alloc] initForGame:NO];
    self.pages = @[self.library, self.settings, self.profile];
    __weak AZHome *weakSelf = self;
    void (^select)(NSURL *) = ^(NSURL *game) {
        weakSelf.profile.game = game;
        [NSUserDefaults.standardUserDefaults setObject:game.lastPathComponent forKey:@"AZSelectedGame"];
        [weakSelf.profile.tableView reloadData];
    };
    self.profile.selectGame = select;
    self.library.gameSelected = select;
    self.library.libraryChanged = ^(NSArray<NSURL *> *games) {
        weakSelf.profile.games = games;
        NSString *saved = [NSUserDefaults.standardUserDefaults stringForKey:@"AZSelectedGame"];
        NSURL *selected = games.firstObject;
        for (NSURL *url in games) if ([url.lastPathComponent isEqual:saved]) { selected=url; break; }
        weakSelf.profile.game = selected;
        if (weakSelf.profile.isViewLoaded) [weakSelf.profile.tableView reloadData];
    };

    self.pager = [UIScrollView new];
    self.pager.delegate = self;
    self.pager.pagingEnabled = YES;
    self.pager.directionalLockEnabled = YES;
    self.pager.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    self.pager.showsHorizontalScrollIndicator = NO;
    self.pager.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:self.pager];
    for (UIViewController *page in self.pages) {
        [self addChildViewController:page];
        [self.pager addSubview:page.view];
        [page didMoveToParentViewController:self];
    }

    self.footer = MakeLabel([NSString stringWithFormat:@"azaharFE  ·  %@", AZVersion()], 13);
    self.footer.font = [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightMedium];
    self.footer.textColor = AZBlue();
    self.tabs = [UITabBar new];
    self.tabs.delegate = self;
    self.tabs.translatesAutoresizingMaskIntoConstraints = NO;
    UITabBarAppearance *barStyle = [UITabBarAppearance new];
    [barStyle configureWithOpaqueBackground]; barStyle.backgroundColor = AZPanel();
    self.tabs.standardAppearance = barStyle;
    if (@available(iOS 15.0, *)) self.tabs.scrollEdgeAppearance = barStyle;
    self.tabs.tintColor = AZBlue();
    self.tabs.unselectedItemTintColor = [UIColor colorWithRed:0.62 green:0.70 blue:0.81 alpha:1];
    NSArray *names = @[@"Library", @"Settings", @"Game Prep"];
    NSArray *symbols = @[@"square.grid.2x2", @"gearshape", @"slider.horizontal.3"];
    NSMutableArray *items = [NSMutableArray array];
    for (NSInteger i=0; i<(NSInteger)names.count; ++i) {
        [items addObject:[[UITabBarItem alloc] initWithTitle:names[i] image:[UIImage systemImageNamed:symbols[i]] tag:i]];
    }
    self.tabs.items = items;
    [self.view addSubview:self.footer]; [self.view addSubview:self.tabs];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [self.pager.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
        [self.pager.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
        [self.pager.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [self.pager.bottomAnchor constraintEqualToAnchor:self.tabs.topAnchor],
        [self.tabs.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor],
        [self.tabs.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [self.tabs.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [self.footer.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [self.footer.bottomAnchor constraintEqualToAnchor:self.tabs.topAnchor constant:-8]
    ]];
    self.footer.backgroundColor = AZNavy();
    [self selectPage:0];
}
- (void)importGame { [self.library importGame]; }

- (void)presentUnofficialBuildWarningIfNeeded {
    if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive ||
        !self.viewIfLoaded.window || self.navigationController.topViewController != self ||
        self.presentedViewController || self.navigationController.presentedViewController) return;

    NSBundle *bundle = NSBundle.mainBundle;
    NSURL *manifest = [bundle URLForResource:@"AZBuildIdentity" withExtension:@"json"];
    NSData *data = manifest ? [NSData dataWithContentsOfURL:manifest] : nil;
    NSURL *sigURL = [bundle URLForResource:@"AZBuildIdentity" withExtension:@"sig"];
    NSData *signature = sigURL ? [NSData dataWithContentsOfURL:sigURL] : nil;
    NSString *token = AZBuildWarningToken(bundle.infoDictionary, data, signature);
    if (!token) return; // Valid signature under pinned publisher key: no startup popup.
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSString *preference = @"AZAcknowledgedUnofficialBuild";
    if ([[defaults stringForKey:preference] isEqualToString:token]) return;

    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Unofficial or unverified build"
        message:@"This copy does not have a verified AzaharFE publisher manifest signature. It may be an independent or modified build. You can continue using all features or visit the official repository for trusted downloads."
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Official repository" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *action) {
            [defaults setObject:token forKey:preference];
            NSURL *url = [NSURL URLWithString:@"https://github.com/TheBillSpence/AzaharFE"];
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
        }]];
    UIAlertAction *continueAction = [UIAlertAction actionWithTitle:@"Continue anyway"
        style:UIAlertActionStyleCancel handler:^(UIAlertAction *action) {
            [defaults setObject:token forKey:preference];
        }];
    [alert addAction:continueAction];
    [self presentViewController:alert animated:YES completion:nil];
}
- (void)jitStatusChanged:(NSNotification *)notification {
    [self refreshLibraryStatus];
    if ([notification.name isEqualToString:UIApplicationDidBecomeActiveNotification])
        [self presentUnofficialBuildWarningIfNeeded];
}
- (void)refreshLibraryStatus {
    if (self.pages[self.page] != self.library) return;
    UILabel *label = (UILabel *)self.jitStatusItem.customView;
    label.text = [AzaharEmulator sessionJITStatus];
    [label sizeToFit];
    CGRect frame = label.frame;
    frame.size.width = MIN(frame.size.width, MIN(142.,self.view.bounds.size.width * .42));
    label.frame = frame;
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self refreshLibraryStatus];
    [self presentUnofficialBuildWarningIfNeeded];
    __weak AZHome *weakSelf = self;
    [self.jitStatusTimer invalidate];
    self.jitStatusTimer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) {
        if (!weakSelf) { [timer invalidate]; return; }
        if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive) [weakSelf refreshLibraryStatus];
    }];
}
- (void)viewWillDisappear:(BOOL)animated {
    [super viewWillDisappear:animated];
    [self.jitStatusTimer invalidate];
    self.jitStatusTimer = nil;
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    CGSize size=self.pager.bounds.size;
    for (NSUInteger i=0; i<self.pages.count; ++i) {
        CGFloat footerHeight = self.pages[i] == self.settings ? self.footer.intrinsicContentSize.height+16 : 0;
        self.pages[i].view.frame=CGRectMake(size.width*i,0,size.width,MAX(0,size.height-footerHeight));
    }
    self.pager.contentSize=CGSizeMake(size.width*self.pages.count,size.height);
    if (self.pageWidth != size.width) {
        self.pageWidth=size.width;
        self.pager.contentOffset=CGPointMake(self.page*size.width,0);
    }
}
- (void)selectPage:(NSInteger)index {
    self.page=index;
    self.tabs.selectedItem=self.tabs.items[index];
    self.title = index == 0 ? nil : self.tabs.selectedItem.title;
    if ([self.pages[index] isKindOfClass:AZSettings.class])
        [((AZSettings *)self.pages[index]).tableView reloadData];
    BOOL isLibrary = self.pages[index] == self.library;
    self.navigationItem.leftBarButtonItem = isLibrary ? self.addGameItem : nil;
    self.navigationItem.rightBarButtonItem = isLibrary ? self.jitStatusItem : self.addGameItem;
    if (isLibrary) {
        [self.library.tableView reloadData];
        [self refreshLibraryStatus];
    }
    self.footer.hidden = self.pages[index] != self.settings;
    for (NSUInteger i=0;i<self.pages.count;++i) self.pages[i].view.accessibilityElementsHidden=(NSInteger)i!=index;
}
- (void)tabBar:(UITabBar *)bar didSelectItem:(UITabBarItem *)item {
    [self selectPage:item.tag];
    [self.pager setContentOffset:CGPointMake(item.tag*self.pager.bounds.size.width,0) animated:!UIAccessibilityIsReduceMotionEnabled()];
}
- (void)syncPage {
    if (self.pager.bounds.size.width>0) {
        NSInteger index=lround(self.pager.contentOffset.x/self.pager.bounds.size.width);
        [self selectPage:MAX(0,MIN((NSInteger)self.pages.count-1,index))];
    }
}
- (void)scrollViewDidEndDecelerating:(UIScrollView *)scrollView { [self syncPage]; }
- (void)scrollViewDidEndScrollingAnimation:(UIScrollView *)scrollView { [self syncPage]; }
- (void)scrollViewDidEndDragging:(UIScrollView *)scrollView willDecelerate:(BOOL)decelerate {
    if (!decelerate) [self syncPage];
}
@end

extern "C" UIViewController *AzaharCreateLibraryController(void) { return [AZHome new]; }
