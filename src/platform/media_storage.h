// SPDX-License-Identifier: MIT
#ifndef CDM_MEDIA_STORAGE_H
#define CDM_MEDIA_STORAGE_H

#include "file_io.h"

#ifdef _WIN32
#include "ipc_protocol.h"

#define MEDIA_STAGE_NAME_MAX 128

typedef struct MediaStage MediaStage;

/* Owns the exclusive stage lock and pins its directory and destination
 * parents. Close files opened from the stage before closing the stage. */
MediaStage *media_stage_open(uint32_t job, const char *reservation,
                             const FileIdentity *identity);
/* Recovery uses the journal's identity even if the original name was moved. */
MediaStage *media_stage_reopen(uint32_t job, const char *reservation,
                               const FileIdentity *identity);
MediaStage *media_stage_reopen_existing(uint32_t job, const char *reservation,
                                        const FileIdentity *identity);
void media_stage_close(MediaStage *stage);
/* Release the lock and remove the stage only if it is empty. Close the stage
 * afterward even if it was nonempty. Never walks or removes unknown files. */
bool media_stage_discard_empty(MediaStage *stage);
/* Visit ASCII stage names with the lock held. The visitor may remove files. */
bool media_stage_visit(MediaStage *stage, void (*visit)(const char *, void *),
                       void *context);

int media_stage_create(MediaStage *stage, const char *name, FileIdentity *identity);
/* Keep a new file delete-pending until its ownership record is durable. */
int media_stage_create_recorded(MediaStage *stage, const char *name,
                                const char *record, const FileIdentity *expected,
                                FileIdentity *identity);
FileHandle media_stage_open_owned(MediaStage *stage, const char *name,
                                  const FileIdentity *identity);
FILE *media_stage_read_owned(MediaStage *stage, const char *name,
                             const FileIdentity *identity, uint64_t *size);
/* Reopen a journal in the locked private namespace after a restart and
 * return its identity for the next replacement. The caller validates format. */
FILE *media_stage_read_journal(MediaStage *stage, const char *name,
                               FileIdentity *identity, uint64_t *size);
bool media_stage_resize(FileHandle file, uint64_t size);
int media_stage_remove_owned(MediaStage *stage, const char *name,
                             const FileIdentity *identity);
/* A NULL expected identity creates a new journal. Replacing an existing one
 * requires its identity. The caller adopts the new identity on success. */
int media_stage_write_journal(MediaStage *stage, const char *name,
                              const FileIdentity *expected, const void *data,
                              size_t size, FileIdentity *identity);
/* Resolve the owned stage file for a local external tool. Keep the stage
 * open through child exit, then reopen the output by identity. */
bool media_stage_file_path(MediaStage *stage, const char *name,
                           const FileIdentity *identity, char *out, size_t size);
/* Pin an owned file against rename and deletion while a helper uses its path. */
FileHandle media_stage_guard_tool_file(MediaStage *stage, const char *name,
                                       const FileIdentity *identity, bool writable);

/* Move an owned file between the stage and its pinned public parent.
 * Return -2 only for a name collision, and -1 for other failures. */
int media_stage_move(MediaStage *stage, const char *name, const char *public_path,
                     const FileIdentity *identity, bool publish);
bool media_stage_public_path_allowed(MediaStage *stage, const char *public_path);
#endif
#endif
