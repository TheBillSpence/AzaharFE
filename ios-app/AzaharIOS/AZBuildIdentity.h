#import <Foundation/Foundation.h>

// Metadata consistency only; external IPA attestation is the trust anchor.
FOUNDATION_EXPORT NSDictionary *AZReadBuildIdentity(NSDictionary *info, NSData *data,
                                                    NSString **status, NSString **keyOut);
FOUNDATION_EXPORT BOOL AZBuildIdentityMatchesCanonicalSource(NSDictionary *identity);
FOUNDATION_EXPORT NSString *AZBuildWarningToken(NSDictionary *info, NSData *data);
