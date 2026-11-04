#ifndef MINIMAL_FREERTOS_CONFIG_OVERLAY_H
#define MINIMAL_FREERTOS_CONFIG_OVERLAY_H
/* Reuse the board/RTOS port settings without the industrial diagnostics hooks.
 * The research image reserves its own bounded heap; production is unchanged. */
#include "../../port/FreeRTOS-Kernel/inc/FreeRTOSConfig.h"
#undef configTOTAL_HEAP_SIZE
#define configTOTAL_HEAP_SIZE (320u * 1024u)
#undef traceTASK_CREATE
#undef traceTASK_DELETE
#define traceTASK_CREATE(task) ((void)(task))
#define traceTASK_DELETE(task) ((void)(task))
#endif
