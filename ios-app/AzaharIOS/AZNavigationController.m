#import "AZNavigationController.h"

@interface AZNavigationController () <UINavigationControllerDelegate>
@property (nonatomic, strong) NSMutableDictionary<NSValue *, NSNumber *> *savedGestureStates;
@end

@implementation AZNavigationController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.delegate = self;
    self.savedGestureStates = [NSMutableDictionary dictionary];
}

- (NSArray<UIGestureRecognizer *> *)backRecognizers {
    NSMutableArray *recognizers = [NSMutableArray array];
    if (self.interactivePopGestureRecognizer)
        [recognizers addObject:self.interactivePopGestureRecognizer];
    if (@available(iOS 26.0, *)) {
        if (self.interactiveContentPopGestureRecognizer &&
            ![recognizers containsObject:self.interactiveContentPopGestureRecognizer])
            [recognizers addObject:self.interactiveContentPopGestureRecognizer];
    }
    return recognizers;
}

- (void)lockGameplayGestures {
    for (UIGestureRecognizer *gesture in [self backRecognizers]) {
        NSValue *key = [NSValue valueWithNonretainedObject:gesture];
        if (!self.savedGestureStates[key])
            self.savedGestureStates[key] = @(gesture.enabled);
        if (gesture.enabled) gesture.enabled = NO;
    }
}

- (void)restoreGameplayGestures {
    for (UIGestureRecognizer *gesture in [self backRecognizers]) {
        NSNumber *saved = self.savedGestureStates[[NSValue valueWithNonretainedObject:gesture]];
        if (saved) gesture.enabled = saved.boolValue;
    }
    [self.savedGestureStates removeAllObjects];
}

- (void)navigationController:(UINavigationController *)navigationController
    willShowViewController:(UIViewController *)controller animated:(BOOL)animated {
    if ([controller conformsToProtocol:@protocol(AZGameplayNavigation)])
        [self lockGameplayGestures];
}

- (void)navigationController:(UINavigationController *)navigationController
    didShowViewController:(UIViewController *)controller animated:(BOOL)animated {
    if ([controller conformsToProtocol:@protocol(AZGameplayNavigation)])
        [self lockGameplayGestures];
    else
        [self restoreGameplayGestures];
    [self setNeedsUpdateOfScreenEdgesDeferringSystemGestures];
    [self setNeedsUpdateOfHomeIndicatorAutoHidden];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    if ([self.topViewController conformsToProtocol:@protocol(AZGameplayNavigation)])
        [self lockGameplayGestures];
}

- (UIViewController *)childViewControllerForScreenEdgesDeferringSystemGestures {
    return self.topViewController;
}

- (UIViewController *)childViewControllerForHomeIndicatorAutoHidden {
    return self.topViewController;
}

@end
