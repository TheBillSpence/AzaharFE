// SPDX-License-Identifier: GPL-3.0-or-later
#import "AZStateArchive.h"
#include <cassert>
#include <initializer_list>
int main() {
    @autoreleasepool {
        NSURL* root = [NSURL fileURLWithPath:[NSTemporaryDirectory()
            stringByAppendingPathComponent:NSUUID.UUID.UUIDString] isDirectory:YES];
        AZState::Key key{0x0004000000081E00, 0xABCD, 97};
        assert(!key.File(root, 0) && !key.File(root, 4));
        for (unsigned i = 1; i <= AZState::Slots; ++i) {
            NSMutableData* data = [NSMutableData dataWithLength:AZState::Header + 512];
            auto* p = static_cast<uint8_t*>(data.mutableBytes) + AZState::Header;
            memcpy(p, "CST\x1b", 4);
            memcpy(p + 4, &key.title, 8);
            p[510] = i;
            assert(AZState::Write(root, key, i, data, nullptr));
            assert([AZState::Read(root, key, i, nullptr) isEqual:data]);
            p[511] = 12;
            assert(AZState::Write(root, key, i, data, nullptr));
            assert([AZState::Read(root, key, i, nullptr) isEqual:data]);
            p[0] = 0;
            assert(!AZState::Write(root, key, i, data, nullptr));
            assert(AZState::Read(root, key, i, nullptr));
            p[0] = 'C';
            for (auto other : {AZState::Key{1,key.code,key.build}, AZState::Key{key.title,2,key.build},
                               AZState::Key{key.title,key.code,42}}) {
                assert([data writeToURL:other.File(root,i) atomically:YES]);
                assert(!AZState::Read(root,other,i,nullptr));
            }
            p[511] ^= 4;
            assert([data writeToURL:key.File(root,i) atomically:YES]);
            assert(!AZState::Read(root,key,i,nullptr));
            data.length = AZState::Header;
            assert([data writeToURL:key.File(root,i) atomically:YES]);
            assert(!AZState::Read(root,key,i,nullptr));
        }
        assert([NSFileManager.defaultManager removeItemAtURL:root error:nullptr]);
    }
}
