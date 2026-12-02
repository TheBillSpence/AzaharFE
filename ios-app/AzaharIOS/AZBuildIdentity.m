#import "AZBuildIdentity.h"
#import <CommonCrypto/CommonDigest.h>

static NSString *AZIdentityDigest(NSData *data) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    NSMutableString *hex = [NSMutableString stringWithCapacity:64];
    for (NSUInteger i = 0; i < sizeof(digest); i++) [hex appendFormat:@"%02x", digest[i]];
    return hex;
}

BOOL AZBuildIdentityMatchesCanonicalSource(NSDictionary *identity) {
    return [identity[@"repository"] isEqual:@"TheBillSpence/AzaharFE"] &&
        [identity[@"ref"] isEqual:@"refs/heads/SUPER-EXPERIMENTAL-DISPLAY"];
}

NSDictionary *AZReadBuildIdentity(NSDictionary *info, NSData *data,
                                  NSString **status, NSString **keyOut) {
    id expected = info[@"AZBuildKey"];
    if (keyOut) *keyOut = [expected isKindOfClass:NSString.class] ? expected : nil;
    if (!data || ![expected isKindOfClass:NSString.class]) {
        if (status) *status = @"Local / unstamped build";
        return nil;
    }
    if (data.length == 0 || data.length > 65536) {
        if (status) *status = @"Build identity mismatch";
        return nil;
    }
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    if (![AZIdentityDigest(data) isEqualToString:expected] ||
        ![object isKindOfClass:NSDictionary.class] ||
        ![object[@"schema"] isEqual:@1] ||
        ![object[@"version"] isEqual:info[@"CFBundleShortVersionString"]] ||
        ![object[@"build"] isEqual:info[@"CFBundleVersion"]]) {
        if (status) *status = @"Build identity mismatch";
        return nil;
    }
    for (NSString *field in @[@"repository", @"ref", @"commit", @"run_id", @"run_attempt"]) {
        id value = object[field];
        if (![value isKindOfClass:NSString.class] || [value length] == 0) {
            if (status) *status = @"Build identity mismatch";
            return nil;
        }
    }
    if (status) *status = AZBuildIdentityMatchesCanonicalSource(object) ?
        @"Build key matches · verify original IPA externally" :
        @"Fork / alternate branch · build key matches";
    return object;
}

NSString *AZBuildWarningToken(NSDictionary *info, NSData *data) {
    // Scope acknowledgment to identifiable build metadata, not Apple signing bytes.
    if (AZBuildIdentityMatchesCanonicalSource(AZReadBuildIdentity(info, data, NULL, NULL))) return nil;
    id key = info[@"AZBuildKey"];
    NSString *expected = [key isKindOfClass:NSString.class] && [key length] == 64 ? key : @"unstamped";
    NSString *actual = data.length > 0 && data.length <= 65536 ? AZIdentityDigest(data) : @"missing";
    return [NSString stringWithFormat:@"%@|%@|%@|%@", info[@"CFBundleShortVersionString"] ?: @"",
            info[@"CFBundleVersion"] ?: @"", expected, actual];
}
