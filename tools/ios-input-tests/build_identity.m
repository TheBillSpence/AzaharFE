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

static NSData *Read(NSString *dir, NSString *name) {
    return [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]];
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        assert(argc == 2);
        NSString *dir = [NSString stringWithUTF8String:argv[1]];
        NSData *data = Read(dir, @"AZBuildIdentity.json");
        NSData *sig = Read(dir, @"AZBuildIdentity.sig");
        NSData *pub = Read(dir, @"test-public-key.raw");
        assert(data.length && sig.length == 64 && pub.length == 32);
        NSMutableDictionary *info = [[NSDictionary dictionaryWithContentsOfFile:
            [dir stringByAppendingPathComponent:@"Info.plist"]] mutableCopy];
        assert(info);
        assert(AZPublisherIdentityVerified(info, data, sig, pub));
        assert(AZBuildWarningTokenForKey(info, data, sig, pub) == nil);
        assert(AZBuildWarningTokenForKey(info, data, nil, pub) != nil);
        assert(AZBuildWarningTokenForKey(info, data, sig, nil) != nil);
        assert(AZBuildWarningTokenForKey(info, nil, sig, pub) != nil);
        assert(AZBuildWarningTokenForKey(info, data, [sig subdataWithRange:NSMakeRange(0,63)], pub) != nil);
        NSMutableData *bad = [sig mutableCopy];
        ((uint8_t *)bad.mutableBytes)[0] ^= 1;
        assert(!AZPublisherIdentityVerified(info, data, bad, pub));
        NSMutableData *wrongKey = [pub mutableCopy];
        ((uint8_t *)wrongKey.mutableBytes)[0] ^= 1;
        assert(!AZPublisherIdentityVerified(info, data, sig, wrongKey));

        NSMutableDictionary *identity = [[NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] mutableCopy];
        identity[@"repository"] = @"fork/AzaharFE";
        NSData *fork = [NSJSONSerialization dataWithJSONObject:identity options:NSJSONWritingSortedKeys error:NULL];
        info[@"AZBuildKey"] = Digest(fork);
        assert(AZBuildWarningTokenForKey(info, fork, sig, pub) != nil);
        identity[@"repository"] = @"TheBillSpence/AzaharFE";
        identity[@"commit"] = @"forged-commit";
        NSData *forged = [NSJSONSerialization dataWithJSONObject:identity options:NSJSONWritingSortedKeys error:NULL];
        info[@"AZBuildKey"] = Digest(forged);
        assert(AZReadBuildIdentity(info, forged, NULL, NULL));
        assert(!AZPublisherIdentityVerified(info, forged, sig, pub)); // Public hash alone cannot forge signature.
        info[@"AZBuildKey"] = Digest(data);
        info[@"CFBundleVersion"] = @"999";
        assert(!AZPublisherIdentityVerified(info, data, sig, pub));
        [info removeObjectForKey:@"AZBuildKey"];
        NSString *token = AZBuildWarningTokenForKey(info, nil, nil, pub);
        assert(token && [token isEqualToString:AZBuildWarningTokenForKey(info, nil, nil, pub)]);
        puts("Ed25519 build warning policy regression passed");
    }
    return 0;
}
