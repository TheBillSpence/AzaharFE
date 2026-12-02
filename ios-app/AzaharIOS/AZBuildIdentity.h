#import <Foundation/Foundation.h>

// Publisher signature covers the manifest, not the installed executable.
FOUNDATION_EXPORT NSDictionary *AZReadBuildIdentity(NSDictionary *info, NSData *data,
                                                    NSString **status, NSString **keyOut);
FOUNDATION_EXPORT BOOL AZBuildIdentityMatchesCanonicalSource(NSDictionary *identity);
FOUNDATION_EXPORT NSData *AZPinnedPublisherKey(void);
FOUNDATION_EXPORT BOOL AZPublisherIdentityVerified(NSDictionary *info, NSData *data,
                                                    NSData *signature, NSData *publicKey);
FOUNDATION_EXPORT NSString *AZBuildWarningTokenForKey(NSDictionary *info, NSData *data,
                                                       NSData *signature, NSData *publicKey);
FOUNDATION_EXPORT NSString *AZBuildWarningToken(NSDictionary *info, NSData *data, NSData *signature);
