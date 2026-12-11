// Button prompts for Xbox and PlayStation pads: the game's glyph atlases patched as RomFS reads them (prompts.c).
#pragma once
#include <stdint.h>

enum {
    STATUS_ICON_SIZE = 28, STATUS_ICON_COLS = 11, STATUS_ICON_ROWS = 7,
    STATUS_BREAK = 66, STATUS_TOPPLE, STATUS_LAUNCH, STATUS_DAZE, STATUS_SLEEP, STATUS_BIND, STATUS_SMASH, STATUS_BURST,
    STATUS_KNOCKBACK, STATUS_BLOWDOWN, STATUS_ENRAGE, STATUS_CALM, STATUS_UNKNOWN
};
void prompts_load_status(uint64_t handle);
const uint8_t *status_icons(void);   // RGBA pixels from the game's status atlas once loaded
int status_icon_loaded(int icon);

// The read hooks of romfs_read and of add-on files (fs_host.c, read_file); file tells the files apart (a RomFS file's
// image offset, an add-on file's key with the top bit set). prompts_payload, before a read at offset: 1 when the read is
// the payload after a patched header, served from the patched copy (*out set). prompts_header, after a read through
// handle: the xbc1 header of a glyph atlas or a palette layout (palette.c) gets the patched file's compressed size; raw
// reads the file without the hooks.
int prompts_payload(uint64_t file, int64_t offset, void *buffer, uint64_t size, uint64_t *out);
void prompts_header(uint64_t handle, uint64_t file, int64_t offset, void *buffer, uint64_t size,
                    uint32_t (*raw)(uint64_t *, uint64_t, int64_t, void *, uint64_t));
