#import <UIKit/UIKit.h>

// Marker used only by the gameplay controller on the main navigation stack.
@protocol AZGameplayNavigation <NSObject>
@end

@interface AZNavigationController : UINavigationController
- (void)lockGameplayGestures;
@end
