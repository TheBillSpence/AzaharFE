#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#import "AZBuildIdentity.h"
#include <assert.h>
#include <stdio.h>

static NSString *Digest(NSData *data) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    NSMutableString *hex = [NSMutableString string];
    for (NSUInteger i = 0; i < sizeof(digest); ++i) [hex appendFormat:@"%02x", digest[i]];
    return hex;
}
static NSData *Encode(NSDictionary *identity) {
    return [NSJSONSerialization dataWithJSONObject:identity options:NSJSONWritingSortedKeys error:NULL];
}
int main(void) {
    @autoreleasepool {
        NSMutableDictionary *info = [@{@"CFBundleShortVersionString":@"1.1.0",
                                       @"CFBundleVersion":@"20"} mutableCopy];
        NSMutableDictionary *identity = [@{@"schema":@1, @"version":@"1.1.0", @"build":@"20",
            @"repository":@"TheBillSpence/AzaharFE", @"ref":@"refs/heads/SUPER-EXPERIMENTAL-DISPLAY",
            @"commit":@"test-commit", @"run_id":@"123", @"run_attempt":@"1"} mutableCopy];
        NSData *data = Encode(identity);
        info[@"AZBuildKey"] = Digest(data);
        assert(AZBuildWarningToken(info, data) == nil);
        assert(AZBuildWarningToken(info, nil) != nil);
        identity[@"repository"] = @"fork/AzaharFE";
        NSData *fork = Encode(identity);
        assert(AZBuildWarningToken(info, fork) != nil); // Changed bytes without a new hash.
        info[@"AZBuildKey"] = Digest(fork);
        NSString *token = AZBuildWarningToken(info, fork);
        assert(token && [token isEqualToString:AZBuildWarningToken(info, fork)]);
        identity[@"repository"] = @"TheBillSpence/AzaharFE";
        identity[@"ref"] = @"refs/heads/other";
        NSData *alternate = Encode(identity);
        info[@"AZBuildKey"] = Digest(alternate);
        assert(AZBuildWarningToken(info, alternate) != nil);
        identity[@"ref"] = @"refs/heads/SUPER-EXPERIMENTAL-DISPLAY";
        data = Encode(identity);
        info[@"AZBuildKey"] = Digest(data);
        info[@"CFBundleVersion"] = @"21";
        assert(AZBuildWarningToken(info, data) != nil);
        info[@"CFBundleVersion"] = @"20";
        [identity removeObjectForKey:@"commit"];
        data = Encode(identity);
        info[@"AZBuildKey"] = Digest(data);
        assert(AZBuildWarningToken(info, data) != nil);
        [info removeObjectForKey:@"AZBuildKey"];
        assert(AZBuildWarningToken(info, nil) != nil);
        NSString *local = AZBuildWarningToken(info, nil);
        info[@"CFBundleVersion"] = @"22";
        assert(![local isEqualToString:AZBuildWarningToken(info, nil)]);
        puts("Build warning policy regression passed");
    }
    return 0;
}
