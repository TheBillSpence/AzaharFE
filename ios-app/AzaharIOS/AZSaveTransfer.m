#import "AZSaveTransfer.h"

static NSArray<NSString *> *SaveFolders(void) { return @[@"sdmc", @"nand"]; }

NSURL *AZSaveRoot(void) {
    NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
        inDomains:NSUserDomainMask].firstObject;
    return [[documents URLByAppendingPathComponent:@"Saves" isDirectory:YES]
        URLByAppendingPathComponent:@"Azahar" isDirectory:YES];
}

NSURL *AZSaveBackupParent(void) {
    NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
        inDomains:NSUserDomainMask].firstObject;
    return [documents URLByAppendingPathComponent:@"Save Backups" isDirectory:YES];
}

static BOOL Fail(NSError **error, NSString *message) {
    if (error) *error = [NSError errorWithDomain:@"AzaharSaveTransfer" code:1
        userInfo:@{NSLocalizedDescriptionKey:message}];
    return NO;
}

static BOOL IsDirectory(NSURL *url) {
    NSNumber *directory = nil, *symlink = nil;
    return [url getResourceValue:&directory forKey:NSURLIsDirectoryKey error:NULL] &&
           directory.boolValue &&
           [url getResourceValue:&symlink forKey:NSURLIsSymbolicLinkKey error:NULL] &&
           !symlink.boolValue;
}

static BOOL IsInside(NSURL *child, NSURL *parent) {
    NSString *a = child.URLByResolvingSymlinksInPath.URLByStandardizingPath.path;
    NSString *b = parent.URLByResolvingSymlinksInPath.URLByStandardizingPath.path;
    return [a isEqualToString:b] || [a hasPrefix:[b stringByAppendingString:@"/"]];
}

static NSURL *Child(NSURL *parent, NSString *name) {
    return [parent URLByAppendingPathComponent:name isDirectory:YES];
}

static BOOL ValidateTree(NSURL *root, NSError **error) {
    if (!IsDirectory(root)) return Fail(error, @"The selected save folder is not a regular directory.");
    __block NSError *enumerationError = nil;
    NSDirectoryEnumerator *entries = [NSFileManager.defaultManager enumeratorAtURL:root
        includingPropertiesForKeys:@[NSURLIsSymbolicLinkKey, NSURLIsDirectoryKey, NSURLIsRegularFileKey]
        options:0 errorHandler:^BOOL(NSURL *url, NSError *failure) {
            enumerationError = failure;
            return NO;
        }];
    if (!entries) return Fail(error, @"Cannot read the selected save folder.");
    for (NSURL *entry in entries) {
        NSDictionary *properties = [entry resourceValuesForKeys:
            @[NSURLIsSymbolicLinkKey, NSURLIsDirectoryKey, NSURLIsRegularFileKey] error:error];
        if (!properties) return NO;
        if ([properties[NSURLIsSymbolicLinkKey] boolValue] ||
            (![properties[NSURLIsDirectoryKey] boolValue] &&
             ![properties[NSURLIsRegularFileKey] boolValue]))
            return Fail(error, @"Save folders cannot contain symbolic links or special files.");
    }
    if (enumerationError) {
        if (error) *error = enumerationError;
        return NO;
    }
    return YES;
}

static NSArray<NSString *> *ExistingFolders(NSURL *root, NSError **error) {
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    for (NSString *name in SaveFolders()) {
        NSURL *url = Child(root, name);
        NSError *failure = nil;
        NSNumber *directory = nil;
        if (![url getResourceValue:&directory forKey:NSURLIsDirectoryKey error:&failure]) {
            if ([failure.domain isEqual:NSCocoaErrorDomain] &&
                (failure.code == NSFileNoSuchFileError || failure.code == NSFileReadNoSuchFileError))
                continue;
            if (error) *error = failure;
            return nil;
        }
        if (!directory.boolValue || !IsDirectory(url)) {
            Fail(error, @"An SD card or NAND entry is not a regular folder.");
            return nil;
        }
        [names addObject:name];
    }
    return names;
}

static NSURL *NewBackup(NSURL *parent, NSString *prefix, NSError **error) {
    NSFileManager *fm = NSFileManager.defaultManager;
    if (![fm createDirectoryAtURL:parent withIntermediateDirectories:YES attributes:nil error:error])
        return nil;
    NSDateFormatter *format = [NSDateFormatter new];
    format.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    format.dateFormat = @"yyyy-MM-dd HH-mm-ss";
    NSString *name = [NSString stringWithFormat:@"%@ %@ %@", prefix,
        [format stringFromDate:NSDate.date], [NSUUID.UUID.UUIDString substringToIndex:8]];
    NSURL *folder = Child(parent, name);
    if (![fm createDirectoryAtURL:Child(folder, @"Azahar") withIntermediateDirectories:YES
        attributes:nil error:error]) return nil;
    // A process interruption during export must not create an apparently complete backup.
    NSURL *marker = [folder URLByAppendingPathComponent:@"Incomplete"];
    if (![@"Save transfer in progress" writeToURL:marker atomically:YES
        encoding:NSUTF8StringEncoding error:error]) {
        [fm removeItemAtURL:folder error:NULL];
        return nil;
    }
    return folder;
}

static BOOL FinishBackup(NSURL *backup, NSError **error) {
    return [NSFileManager.defaultManager removeItemAtURL:
        [backup URLByAppendingPathComponent:@"Incomplete"] error:error];
}

NSURL *AZExportSaves(NSURL *root, NSURL *destination, NSError **error) {
    NSFileManager *fm = NSFileManager.defaultManager;
    if (!IsDirectory(root)) {
        Fail(error, @"No saves found. Save in a game and stop it first.");
        return nil;
    }
    if (!IsDirectory(destination) || IsInside(destination, root)) {
        Fail(error, @"Choose a folder outside the live Azahar save directory.");
        return nil;
    }
    NSArray<NSString *> *names = ExistingFolders(root, error);
    if (!names) return nil;
    if (!names.count) {
        Fail(error, @"No SD card or NAND save folders found.");
        return nil;
    }
    for (NSString *name in names)
        if (!ValidateTree(Child(root, name), error)) return nil;
    NSURL *backup = NewBackup(destination, @"AzaharFE Saves", error);
    if (!backup) return nil;
    for (NSString *name in names) {
        if (![fm copyItemAtURL:Child(root, name) toURL:Child(Child(backup, @"Azahar"), name)
            error:error]) {
            [fm removeItemAtURL:backup error:NULL];
            return nil;
        }
    }
    if (!FinishBackup(backup, error)) return nil;
    return backup;
}

NSURL *AZImportSaves(NSURL *source, NSURL *root, NSURL *backupParent, NSError **error) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *incoming = nil;
    NSArray<NSString *> *names = nil;
    // Accept our exported folder, an older Files/Saves folder, the actual
    // Azahar folder, or a copied Documents folder.
    for (NSURL *candidate in @[source, Child(source, @"Azahar"),
                               Child(Child(source, @"Saves"), @"Azahar")]) {
        if (!IsDirectory(candidate)) continue;
        names = ExistingFolders(candidate, error);
        if (!names) return nil;
        if (names.count) { incoming = candidate; break; }
    }
    if (!incoming || IsInside(incoming, root)) {
        Fail(error, @"Choose an exported backup or an older Saves/Azahar folder, not the live saves.");
        return nil;
    }
    for (NSURL *parent in @[source, incoming, incoming.URLByDeletingLastPathComponent]) {
        if ([fm fileExistsAtPath:[parent URLByAppendingPathComponent:@"Incomplete"].path]) {
            Fail(error, @"This backup did not finish exporting. Choose a completed backup.");
            return nil;
        }
    }
    for (NSString *name in names)
        if (!ValidateTree(Child(incoming, name), error)) return nil;
    if (![fm createDirectoryAtURL:root withIntermediateDirectories:YES attributes:nil error:error])
        return nil;
    if (!IsDirectory(root) || IsInside(backupParent, root)) {
        Fail(error, @"The local save or backup directory is invalid.");
        return nil;
    }
    NSArray<NSString *> *existing = ExistingFolders(root, error);
    if (!existing) return nil;
    // Stage on the same filesystem before changing live saves. Copy the
    // old folders to a separate recovery backup before any replacement.
    NSURL *stage = Child(root.URLByDeletingLastPathComponent,
        [@".save-import-" stringByAppendingString:NSUUID.UUID.UUIDString]);
    if (![fm createDirectoryAtURL:stage withIntermediateDirectories:NO attributes:nil error:error])
        return nil;
    for (NSString *name in names) {
        if (![fm copyItemAtURL:Child(incoming, name) toURL:Child(stage, name) error:error]) {
            [fm removeItemAtURL:stage error:NULL];
            return nil;
        }
    }
    NSURL *backup = NewBackup(backupParent, @"Before Import", error);
    if (!backup) { [fm removeItemAtURL:stage error:NULL]; return nil; }
    NSURL *backupRoot = Child(backup, @"Azahar");
    for (NSString *name in existing) {
        if (!ValidateTree(Child(root, name), error) ||
            ![fm copyItemAtURL:Child(root, name) toURL:Child(backupRoot, name) error:error]) {
            [fm removeItemAtURL:backup error:NULL];
            [fm removeItemAtURL:stage error:NULL];
            return nil;
        }
    }
    if (!FinishBackup(backup, error)) {
        [fm removeItemAtURL:stage error:NULL];
        return nil;
    }
    // Keep renamed originals until every incoming folder is installed.
    NSMutableArray<NSString *> *moved = [NSMutableArray array];
    NSMutableArray<NSString *> *installed = [NSMutableArray array];
    NSError *failure = nil;
    for (NSString *name in names) {
        NSURL *live = Child(root, name);
        if ([existing containsObject:name]) {
            if (![fm moveItemAtURL:live toURL:Child(stage, [@"old-" stringByAppendingString:name])
                error:&failure]) break;
            [moved addObject:name];
        }
        if (![fm moveItemAtURL:Child(stage, name) toURL:live error:&failure]) break;
        [installed addObject:name];
    }
    if (installed.count != names.count) {
        BOOL restored = YES;
        for (NSString *name in installed)
            if (![fm removeItemAtURL:Child(root, name) error:NULL]) restored = NO;
        for (NSString *name in moved)
            if (![fm moveItemAtURL:Child(stage, [@"old-" stringByAppendingString:name])
                toURL:Child(root, name) error:NULL]) restored = NO;
        if (restored) [fm removeItemAtURL:stage error:NULL];
        NSString *detail = [NSString stringWithFormat:@"%@\nOriginal saves are in Save Backups/%@.%@",
            failure.localizedDescription ?: @"Import did not finish.", backup.lastPathComponent,
            restored ? @"" : @" Automatic rollback was incomplete; reimport that backup before playing."];
        Fail(error, detail);
        return nil;
    }
    [fm removeItemAtURL:stage error:NULL];
    return backup;
}
