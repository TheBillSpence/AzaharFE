// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#include <cstdint>
#include <cstring>

// Only read private slots written by this app. The core archive is specific
// to the running revision. Keep a slot's metadata and payload in one rename.
namespace AZState {
constexpr NSUInteger Slots = 3;
constexpr NSUInteger MaxBytes = 384ull << 20;
constexpr NSUInteger Header = 80;
struct Key {
    uint64_t title, code, build;
    bool Valid(NSUInteger slot) const { return title && code && build && slot && slot <= Slots; }
    NSURL* File(NSURL* root, NSUInteger slot) const {
        if (!root || !Valid(slot)) return nil;
        return [root URLByAppendingPathComponent:[NSString stringWithFormat:
            @"%016llX-%016llX-%llu-%lu.azs", (unsigned long long)title,
            (unsigned long long)code, (unsigned long long)build, (unsigned long)slot]];
    }
};
inline void Metadata(uint64_t (&fields)[6], Key key, NSUInteger slot, NSUInteger bytes) {
    fields[0] = 0x0131545345465A41ULL;
    fields[1] = key.title;
    fields[2] = key.code;
    fields[3] = key.build;
    fields[4] = slot;
    fields[5] = bytes;
}
inline bool ValidCore(const uint8_t* p, NSUInteger size, Key key) {
    return size > 256 && size <= MaxBytes && !memcmp(p, "CST\x1b", 4) &&
           !memcmp(p + 4, &key.title, 8);
}
inline bool Write(NSURL* root, Key key, NSUInteger slot, NSMutableData* data, NSError** error) {
    if (!root || !key.Valid(slot) || data.length <= Header || data.length > MaxBytes + Header)
        return false;
    auto* p = static_cast<uint8_t*>(data.mutableBytes);
    const NSUInteger size = data.length - Header;
    if (!p || !ValidCore(p + Header, size, key)) return false;
    uint64_t fields[6];
    Metadata(fields, key, slot, size);
    static_assert(sizeof(fields) + CC_SHA256_DIGEST_LENGTH == Header);
    memcpy(p, fields, sizeof(fields));
    CC_SHA256(p + Header, (CC_LONG)size, p + sizeof(fields));
    if (![NSFileManager.defaultManager createDirectoryAtURL:root withIntermediateDirectories:YES
                                          attributes:nil error:error]) return false;
    return [data writeToURL:key.File(root, slot) options:NSDataWritingAtomic error:error];
}
inline NSData* Read(NSURL* root, Key key, NSUInteger slot, NSError** error) {
    NSURL* file = key.File(root, slot);
    if (!file) return nil;
    NSDictionary* attrs = [NSFileManager.defaultManager attributesOfItemAtPath:file.path error:error];
    if (![attrs.fileType isEqualToString:NSFileTypeRegular] || attrs.fileSize <= Header ||
        attrs.fileSize > MaxBytes + Header) return nil;
    NSData* data = [NSData dataWithContentsOfURL:file options:NSDataReadingMappedIfSafe error:error];
    if (!data || data.length != attrs.fileSize) return nil;
    const auto* p = static_cast<const uint8_t*>(data.bytes);
    const NSUInteger size = data.length - Header;
    uint64_t fields[6];
    Metadata(fields, key, slot, size);
    if (memcmp(p, fields, sizeof(fields)) || !ValidCore(p + Header, size, key)) return nil;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(p + Header, (CC_LONG)size, digest);
    return memcmp(p + sizeof(fields), digest, sizeof(digest)) ? nil : data;
}
} // namespace AZState
