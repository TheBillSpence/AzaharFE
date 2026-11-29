#import <Foundation/Foundation.h>

// The save root is Documents/Saves/Azahar. Backups contain Azahar/sdmc
// and Azahar/nand, not ROMs, caches or serialized emulator states.
#ifdef __cplusplus
extern "C" {
#endif

NSURL *AZSaveRoot(void);
NSURL *AZSaveBackupParent(void);
NSURL *AZExportSaves(NSURL *root, NSURL *destination, NSError **error);
NSURL *AZImportSaves(NSURL *source, NSURL *root, NSURL *backupParent, NSError **error);

#ifdef __cplusplus
}
#endif
