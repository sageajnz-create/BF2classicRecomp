#ifndef BF2_GAME_SETUP_H
#define BF2_GAME_SETUP_H

#include <stddef.h>
#include <stdio.h>

/* Find the directory holding the extracted Xbox disc (default.xbe and the
 * data folders) and write it, UTF-8, to out_dir.
 *
 * Looks at the linked folder (RECOMP_GAME_DIR, `game_dir=` in bf2_recomp.ini),
 * then the usual places beside the game. When nothing is found -- a first
 * launch -- or RECOMP_SETUP is set, it explains what is needed and opens the
 * system file picker so the player can link an extracted folder or pick a
 * disc image, which is unpacked once. The choice is saved to bf2_recomp.ini.
 *
 * Returns 0 if the player quit setup or no files could be found. */
int game_setup_locate(char *out_dir, size_t out_size);

/* Headless RecompLauncher Easy Setup prepare step.
 * Validates an existing game_files install or imports an uncompressed Xbox
 * Battlefront II (2005) ISO/XISO or extracted folder into
 * <install_dir>/game_files, emitting `progress <0..1> <label>` or
 * `wrong-input game <reason>` lines to stdout. Returns 0 on success. */
int game_setup_prepare(const char *install_dir, const char *game_source);

/* fopen / mkdir taking UTF-8 paths on every host. game_setup_mkdir returns
 * nonzero if the directory exists afterwards. */
FILE *game_setup_fopen(const char *path, const char *mode);
int game_setup_mkdir(const char *path);

#endif
