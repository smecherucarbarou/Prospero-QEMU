/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_TITANIA_FTL_H
#define PROSPERO_TITANIA_FTL_H

#include "hw/nvme/nvme.h"

/* Host-private virtual-media format, not a Sony NAND serialization. */
#define TITANIA_FTL_LPS (16384 + 1024)
#define TITANIA_FTL_SLOT (4096 + TITANIA_FTL_LPS * 32)
typedef struct TitaniaFtl {
    BlockBackend *metadata;
    BlockBackend *data;
    bool opened;
    bool failed;
    bool transition;
    bool committing;
    uint8_t *image;
    uint64_t generation;
    uint64_t capacity[3];
    uint32_t geometry;
    uint8_t migration_has_media;
    uint8_t migration_fingerprint[32];
} TitaniaFtl;

TitaniaFtl *prospero_titania_native_ftl(NvmeCtrl *n);
void titania_ftl_realize(TitaniaFtl *s, NvmeCtrl *n, Error **errp);
uint16_t titania_ftl_admin(TitaniaFtl *s, NvmeRequest *req);
bool titania_ftl_identify(NvmeCtrl *n, NvmeRequest *req, uint16_t *status);
bool titania_ftl_io(NvmeCtrl *n, NvmeRequest *req, uint16_t *status);
void titania_ftl_reset(TitaniaFtl *s);
void titania_ftl_transport_stop(TitaniaFtl *s);
extern const VMStateDescription vmstate_titania_native_ftl;
/* MP4 storage handoff: a read-only view of the same mounted virtual medium.
 * -ENODEV means the optional native model is absent; other errors mean that
 * a configured medium is not available. No mount/readiness transition here. */
int prospero_titania_ftl_geometry(uint32_t *geometry, uint64_t capacity[3]);

typedef enum TitaniaLpOp {
    TITANIA_LP_QUERY,
    TITANIA_LP_CREATE,
    TITANIA_LP_DELETE,
    TITANIA_LP_ACTIVATE,
    TITANIA_LP_DEACTIVATE,
} TitaniaLpOp;
int titania_ftl_lp(TitaniaFtl *s, unsigned ns, unsigned lp, TitaniaLpOp op,
                  unsigned blocks, uint64_t *descriptor);
int prospero_titania_ftl_lp(unsigned ns, unsigned lp, TitaniaLpOp op,
                           unsigned blocks, uint64_t *descriptor);

#endif
