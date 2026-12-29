#ifndef ROCKJS_EMBEDDED_H
#define ROCKJS_EMBEDDED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Execute a trusted program linked into this executable by the matching rockjsc.
 * Bytecode can contain arbitrary VM instructions. Never accept external data. */
int rockjs_run_embedded(const uint8_t *program, size_t length, int argc, char **argv);

#ifdef __cplusplus
}
#endif
#endif
