#ifndef ML_HEIF_DIRECT_QMMF_H
#define ML_HEIF_DIRECT_QMMF_H

#include "heif_direct_layout.h"

#define ML_HEIF_ADAPTOR "/usr/lib/libqmmf_camera_adaptor.so"

const struct ml_heif_direct_layout *ml_heif_qmmf_allocation_layout(void);
int ml_heif_qmmf_allocator_matches(uintptr_t entry);

#endif
