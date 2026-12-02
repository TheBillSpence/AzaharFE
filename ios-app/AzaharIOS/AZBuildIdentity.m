#import "AZBuildIdentity.h"
#import <CommonCrypto/CommonDigest.h>
#import "AZPublisherKey.h"
#include <stdint.h>
#include <string.h>

extern int32_t AZEd25519Verify(const uint8_t *message, intptr_t messageLength,
                              const uint8_t *signature, intptr_t signatureLength,
                              const uint8_t *publicKey, intptr_t keyLength);

static int AZHexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

NSData *AZPinnedPublisherKey(void) {
    const char *hex = AZ_PUBLISHER_PUBLIC_KEY_HEX;
    if (strlen(hex) != 64) return nil;
    uint8_t raw[32];
    for (NSUInteger i = 0; i < sizeof(raw); ++i) {
        int hi = AZHexNibble(hex[2*i]), lo = AZHexNibble(hex[2*i+1]);
        if (hi < 0 || lo < 0) return nil;
        raw[i] = (uint8_t)((hi << 4) | lo);
    }
    return [NSData dataWithBytes:raw length:sizeof(raw)];
}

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
        @"Canonical metadata matches · signature not yet checked" :
        @"Fork / alternate branch · build key matches";
    return object;
}

BOOL AZPublisherIdentityVerified(NSDictionary *info, NSData *data,
                                 NSData *signature, NSData *publicKey) {
    if (signature.length != 64 || publicKey.length != 32 ||
        !AZBuildIdentityMatchesCanonicalSource(AZReadBuildIdentity(info, data, NULL, NULL))) return NO;
    return AZEd25519Verify(data.bytes, (intptr_t)data.length,
                           signature.bytes, (intptr_t)signature.length,
                           publicKey.bytes, (intptr_t)publicKey.length) == 1;
}

NSString *AZBuildWarningTokenForKey(NSDictionary *info, NSData *data,
                                    NSData *signature, NSData *publicKey) {
    if (AZPublisherIdentityVerified(info, data, signature, publicKey)) return nil;
    id key = info[@"AZBuildKey"];
    NSString *expected = [key isKindOfClass:NSString.class] && [key length] == 64 ? key : @"unstamped";
    NSString *actual = data.length > 0 && data.length <= 65536 ? AZIdentityDigest(data) : @"missing";
    NSString *sig = signature.length == 64 ? AZIdentityDigest(signature) : @"unsigned";
    NSString *trust = publicKey.length == 32 ? AZIdentityDigest(publicKey) : @"unconfigured";
    return [NSString stringWithFormat:@"ed25519|%@|%@|%@|%@|%@|%@",
            info[@"CFBundleShortVersionString"] ?: @"", info[@"CFBundleVersion"] ?: @"",
            expected, actual, sig, trust];
}

NSString *AZBuildWarningToken(NSDictionary *info, NSData *data, NSData *signature) {
    return AZBuildWarningTokenForKey(info, data, signature, AZPinnedPublisherKey());
}
