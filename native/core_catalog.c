#include "catalog.h"

// The core image has no Limine preload module. Downloadable apps have a
// separate, release-pinned catalog and become available after installation.
const uint32_t zos_catalog_count = 0;
const struct zos_catalog_item zos_catalog[1] = {{0}};
