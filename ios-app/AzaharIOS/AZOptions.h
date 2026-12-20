#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN
FOUNDATION_EXPORT NSArray<NSString *> *AZOptionKeys(void);
FOUNDATION_EXPORT NSArray<NSString *> *AZDisplayKeys(void);
FOUNDATION_EXPORT NSString *AZOptionTitle(NSString *key);
FOUNDATION_EXPORT NSArray<NSString *> *AZChoices(NSString *key);
FOUNDATION_EXPORT NSString *AZChoiceTitle(NSString *key, NSString *value);
FOUNDATION_EXPORT NSString *AZValue(NSString *key, NSURL *_Nullable game);
FOUNDATION_EXPORT BOOL AZHasOverride(NSString *key, NSURL *game);
FOUNDATION_EXPORT void AZSetValue(NSString *key, NSString *_Nullable value, NSURL *_Nullable game);
FOUNDATION_EXPORT NSDictionary<NSString *, NSString *> *AZLaunchOptions(NSURL *_Nullable game);
FOUNDATION_EXPORT NSDictionary<NSString *, NSString *> *AZRecoveryOptions(
    NSDictionary<NSString *, NSString *> *options, NSString *_Nullable interruptedStage);
FOUNDATION_EXPORT BOOL AZLaunchOptionsRequireRestart(NSDictionary<NSString *, NSString *> *before,
                                                    NSDictionary<NSString *, NSString *> *after);
FOUNDATION_EXPORT void AZRestoreGameDefaults(NSURL *game);
FOUNDATION_EXPORT void AZResetGameOptions(NSURL *game);
NS_ASSUME_NONNULL_END
