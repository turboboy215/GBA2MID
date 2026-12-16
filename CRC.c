/* CRC32 (IEEE 802.3, reflected) - self-contained replacement for zlib crc32() */
#include "CRC.h"

#include <stdint.h>
#include <stdio.h>

static uint32_t crc_table[256];
static int crc_table_ready = 0;

static void crc_build_table(void)
{
    uint32_t c;
    int n;
    int k;

    for (n = 0; n < 256; n++)
    {
        c = (uint32_t)n;
        for (k = 0; k < 8; k++)
        {
            if (c & 1U)
                c = 0xEDB88320UL ^ (c >> 1);
            else
                c >>= 1;
        }
        crc_table[n] = c;
    }
    crc_table_ready = 1;
}

unsigned long crc32(unsigned long crc, const unsigned char *buf,
                    unsigned int len)
{
    uint32_t c;

    if (buf == 0)
        return 0;

    if (!crc_table_ready)
        crc_build_table();

    c = (uint32_t)crc ^ 0xFFFFFFFFUL;
    while (len--)
        c = crc_table[(c ^ *buf++) & 0xFFU] ^ (c >> 8);

    return (unsigned long)(c ^ 0xFFFFFFFFUL);
}

/* CRC-32 of a whole file, read 64 KiB at a time. Returns 0 on a read error. */
unsigned long crc32_file(FILE* f, unsigned long* size_out)
{
    static unsigned char buf[0x10000];
    unsigned long crc = 0, size = 0;
    size_t got;

    rewind(f);
    while ((got = fread(buf, 1, sizeof buf, f)) > 0)
    {
        crc = crc32(crc, buf, (unsigned int)got);
        size += (unsigned long)got;
    }
    if (ferror(f))
        return 0;
    if (size_out)
        *size_out = size;
    rewind(f);
    return crc;
}