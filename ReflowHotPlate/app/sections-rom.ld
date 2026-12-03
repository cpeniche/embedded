#include <zephyr/linker/iterable_sections.h>

/* HTTP resources of the reflow_http service (web.c) */
ITERABLE_SECTION_ROM(http_resource_desc_reflow_http, Z_LINK_ITERABLE_SUBALIGN)
