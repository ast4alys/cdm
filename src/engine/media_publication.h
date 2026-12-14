// SPDX-License-Identifier: MIT
#ifndef CDM_MEDIA_PUBLICATION_H
#define CDM_MEDIA_PUBLICATION_H

#ifdef _WIN32
#include "../persistence/db.h"

/* Takes an open stage and the desired public paths. Success means the paths
 * and identities are committed. The scheduler still has to scan and finish. */
int media_publish(uint32_t job, MediaStage *stage, DbMediaPublication *publication);
/* 1: committed files ready to scan, 0: no publication or rolled back to
 * staging, -1: recovery conflict. Committed metadata survives until DONE. */
int media_recover_publication(uint32_t job, DbOwnedMedia *output);
#endif
#endif
