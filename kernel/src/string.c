#include <stddef.h>
#include <stdint.h>

/*
 * The four functions a freestanding compiler may call on its own (struct copies, zeroing).
 * Simple byte loops for now: the kernel does not copy much yet
 */

void *memcpy(void *restrict destination, const void *restrict source, size_t count)
{
    uint8_t *to = destination;
    const uint8_t *from = source;
    for(size_t index = 0; index < count; index++)
    {
        to[index] = from[index];
    }
    return destination;
}

void *memset(void *destination, int value, size_t count)
{
    uint8_t *to = destination;
    for(size_t index = 0; index < count; index++)
    {
        to[index] = (uint8_t)value;
    }
    return destination;
}

void *memmove(void *destination, const void *source, size_t count)
{
    uint8_t *to = destination;
    const uint8_t *from = source;
    if(to < from)
    {
        for(size_t index = 0; index < count; index++)
        {
            to[index] = from[index];
        }
    }
    else
    {
        for(size_t index = count; index > 0; index--)
        {
            to[index - 1] = from[index - 1];
        }
    }
    return destination;
}

int memcmp(const void *left, const void *right, size_t count)
{
    const uint8_t *a = left;
    const uint8_t *b = right;
    for(size_t index = 0; index < count; index++)
    {
        if(a[index] != b[index])
        {
            return a[index] < b[index] ? -1 : 1;
        }
    }
    return 0;
}
