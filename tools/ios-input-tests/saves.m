#import <Foundation/Foundation.h>
#import "AZSaveTransfer.h"
#include <assert.h>

static NSURL *Child(NSURL *parent, NSString *path) {
    return [parent URLByAppendingPathComponent:path];
}
static void Put(NSURL *root, NSString *path, NSString *value) {
    NSError *error = nil;
    NSURL *file = Child(root, path);
    assert([NSFileManager.defaultManager createDirectoryAtURL:file.URLByDeletingLastPathComponent
        withIntermediateDirectories:YES attributes:nil error:&error]);
    assert([value writeToURL:file atomically:YES encoding:NSUTF8StringEncoding error:&error]);
}
static NSString *Get(NSURL *root, NSString *path) {
    return [NSString stringWithContentsOfURL:Child(root,path) encoding:NSUTF8StringEncoding error:NULL];
}

int main(void) {
    @autoreleasepool {
        NSFileManager *fm = NSFileManager.defaultManager;
        NSURL *temp = Child([NSURL fileURLWithPath:NSTemporaryDirectory()], NSUUID.UUID.UUIDString);
        NSURL *source = Child(temp, @"Old/Saves/Azahar");
        NSURL *target = Child(temp, @"New/Saves/Azahar");
        NSURL *exports = Child(temp, @"Exports");
        NSURL *backups = Child(temp, @"New/Save Backups");
        NSError *error = nil;
        assert([fm createDirectoryAtURL:exports withIntermediateDirectories:YES attributes:nil error:&error]);
        Put(source, @"sdmc/Nintendo 3DS/title/save.dat", @"old game");
        Put(source, @"nand/profile.bin", @"old NAND");
        Put(source, @"shader/cache.bin", @"not a save");
        Put(target, @"sdmc/Nintendo 3DS/title/save.dat", @"new game");
        Put(target, @"nand/profile.bin", @"new NAND");
        Put(target, @"shader/cache.bin", @"keep local cache");
        NSURL *exported = AZExportSaves(source, exports, &error);
        if (!exported) NSLog(@"Export failed: %@", error);
        assert(exported);
        assert([Get(exported, @"Azahar/sdmc/Nintendo 3DS/title/save.dat") isEqual:@"old game"]);
        assert(!Get(exported, @"Azahar/shader/cache.bin"));
        assert(![fm fileExistsAtPath:Child(exported, @"Incomplete").path]);
        NSURL *backup = AZImportSaves(exported, target, backups, &error);
        if (!backup) NSLog(@"Import failed: %@", error);
        assert(backup);
        assert([Get(target, @"sdmc/Nintendo 3DS/title/save.dat") isEqual:@"old game"]);
        assert([Get(target, @"nand/profile.bin") isEqual:@"old NAND"]);
        assert([Get(target, @"shader/cache.bin") isEqual:@"keep local cache"]);
        assert([Get(backup, @"Azahar/sdmc/Nintendo 3DS/title/save.dat") isEqual:@"new game"]);
        assert([Get(backup, @"Azahar/nand/profile.bin") isEqual:@"new NAND"]);
        // Old Files/Saves folder, with only SD data: do not erase NAND.
        NSURL *partial = Child(temp, @"Partial/Saves/Azahar");
        Put(partial, @"sdmc/save.dat", @"partial");
        assert(AZImportSaves(partial.URLByDeletingLastPathComponent, target, backups, &error));
        assert([Get(target, @"sdmc/save.dat") isEqual:@"partial"]);
        assert([Get(target, @"nand/profile.bin") isEqual:@"old NAND"]);
        // Reject interrupted backup, direct self-import, and symbolic links.
        Put(exported, @"Incomplete", @"interrupted");
        assert(!AZImportSaves(exported, target, backups, &error));
        assert(!AZImportSaves(target, target, backups, &error));
        NSURL *bad = Child(temp, @"Bad");
        Put(bad, @"sdmc/save.dat", @"bad");
        assert([fm createSymbolicLinkAtURL:Child(bad, @"sdmc/link") withDestinationURL:source error:&error]);
        assert(!AZImportSaves(bad, target, backups, &error));
        assert([Get(target, @"sdmc/save.dat") isEqual:@"partial"]);
        // Fresh destination, no preexisting NAND or SD.
        NSURL *fresh = Child(temp, @"Fresh/Saves/Azahar");
        assert(AZImportSaves(partial, fresh, Child(temp, @"Fresh/Backups"), &error));
        assert([Get(fresh, @"sdmc/save.dat") isEqual:@"partial"]);
        assert([fm removeItemAtURL:temp error:&error]);
        NSLog(@"Save transfer round trip, rollback backup, partial import and rejection tests passed");
    }
    return 0;
}
