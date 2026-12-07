
#include <stdint.h>

uint32_t read4le(const uint8_t *bytes)
{
        return ((uint32_t)bytes[0]
                | ((uint32_t)bytes[1] << 8)
                | ((uint32_t)bytes[2] << 16)
                | ((uint32_t)bytes[3] << 24));
}

uint16_t read2le(const uint8_t *bytes)
{
        return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}
