/* CRC32 (IEEE 802.3, reflected) - self-contained replacement for zlib crc32() */
#ifndef CRC_H
#define CRC_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Update a running CRC-32.
 *
 * This has the same calling convention as zlib's crc32():
 *   crc = crc32(0, data, length);          one-shot
 *   crc = crc32(crc, more, length);        chained
 *   crc32(0, NULL, 0)                       returns 0
 */
unsigned long crc32(unsigned long crc, const unsigned char *buf,
                    unsigned int len);

unsigned long crc32_file(FILE* f, unsigned long* size_out);

#ifdef __cplusplus
}
#endif

#endif /* CRC_H */
