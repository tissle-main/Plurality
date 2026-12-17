#include <stddef.h>
#include <stdint.h>

/*
 * The four functions a freestanding compiler may call on its own (struct copies, zeroing).
 * memcpy, memset and memmove (forward) use "rep movsb/stosb": fast on every x86-64 since Ivy Bridge (ERMSB), and the
 * kernel zeroes whole 2 MiB pages
 */

void *memcpy(void *restrict destination, const void *restrict source, size_t count)
{
    void *to = destination;
    __asm__ volatile("rep movsb" : "+D"(to), "+S"(source), "+c"(count) : : "memory");
    return destination;
}

void *memset(void *destination, int value, size_t count)
{
    void *to = destination;
    __asm__ volatile("rep stosb" : "+D"(to), "+c"(count) : "a"(value) : "memory");
    return destination;
}

void *memmove(void *destination, const void *source, size_t count)
{
    uint8_t *to = destination;
    const uint8_t *from = source;
    if(to <= from || to >= from + count)
    {
        /* A forward copy is right when the destination is below the source, even if they overlap: "rep movsb" copies
         * byte after byte in order. HandleGC moves every object this way */
        __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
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

size_t strlen(const char *text)
{
    size_t length = 0;
    while(text[length] != '\0')
    {
        length++;
    }
    return length;
}

int strcmp(const char *left, const char *right)
{
    while(*left != '\0' && *left == *right)
    {
        left++;
        right++;
    }
    return (unsigned char)*left - (unsigned char)*right;
}

int strncmp(const char *left, const char *right, size_t count)
{
    for(size_t index = 0; index < count; index++)
    {
        if(left[index] != right[index] || left[index] == '\0')
        {
            return (unsigned char)left[index] - (unsigned char)right[index];
        }
    }
    return 0;
}
