#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/io.h>
#include <plurality/print.h>
#include <plurality/serial.h>
#include <plurality/spinlock.h>

/* Whole kprintf calls do not mix between CPUs. panic does not take it: it must print even if the lock is held */
static struct spinlock print_lock = SPINLOCK_INIT;

/*
 * One formatter for every destination: the serial log (kprintf) and buffers (ksnprintf). A sink receives the characters;
 * it counts them all, even those that do not fit
 */
struct sink
{
    void (*put)(struct sink *sink, char c);
    char *buffer;
    size_t capacity;
    size_t length;
};

static void put_serial(struct sink *sink, char c)
{
    serial_write_char(c);
    sink->length++;
}

static void put_buffer(struct sink *sink, char c)
{
    /* The last byte is kept for the terminating zero */
    if(sink->length + 1 < sink->capacity)
    {
        sink->buffer[sink->length] = c;
    }
    sink->length++;
}

struct spec
{
    bool left;          /* '-': pad on the right */
    bool alternate;     /* '#': 0x before hexadecimal numbers */
    char pad;           /* ' ', or '0' with the '0' flag */
    int width;
    int precision;      /* for %s: at most this many characters; -1 = all */
};

static void put_repeated(struct sink *sink, char c, int count)
{
    for(int index = 0; index < count; index++)
    {
        sink->put(sink, c);
    }
}

/* A field: prefix (sign, 0x) and body, padded to the width */
static void put_field(struct sink *sink, const struct spec *spec, const char *prefix, const char *body, int body_length)
{
    int prefix_length = 0;
    while(prefix[prefix_length] != '\0')
    {
        prefix_length++;
    }
    int padding = spec->width - prefix_length - body_length;
    if(!spec->left && spec->pad == ' ')
    {
        put_repeated(sink, ' ', padding);
    }
    for(int index = 0; index < prefix_length; index++)
    {
        sink->put(sink, prefix[index]);
    }
    /* Zeros go between the prefix and the digits: -0042, 0x00ff */
    if(!spec->left && spec->pad == '0')
    {
        put_repeated(sink, '0', padding);
    }
    for(int index = 0; index < body_length; index++)
    {
        sink->put(sink, body[index]);
    }
    if(spec->left)
    {
        put_repeated(sink, ' ', padding);
    }
}

static void put_number(struct sink *sink, const struct spec *spec, uint64_t magnitude, bool negative, unsigned base,
    bool upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char reversed[64];
    int length = 0;
    do
    {
        reversed[length++] = digits[magnitude % base];
        magnitude /= base;
    }
    while(magnitude != 0);
    char body[64];
    for(int index = 0; index < length; index++)
    {
        body[index] = reversed[length - 1 - index];
    }
    const char *prefix = negative ? "-" : spec->alternate && base == 16 ? (upper ? "0X" : "0x") : "";
    put_field(sink, spec, prefix, body, length);
}

static void format(struct sink *sink, const char *text, va_list arguments)
{
    for(const char *cursor = text; *cursor != '\0'; cursor++)
    {
        if(*cursor != '%')
        {
            sink->put(sink, *cursor);
            continue;
        }
        cursor++;

        struct spec spec = { .left = false, .alternate = false, .pad = ' ', .width = 0, .precision = -1 };
        for(;; cursor++)
        {
            if(*cursor == '-')
            {
                spec.left = true;
            }
            else if(*cursor == '#')
            {
                spec.alternate = true;
            }
            else if(*cursor == '0')
            {
                spec.pad = '0';
            }
            else
            {
                break;
            }
        }
        if(*cursor == '*')
        {
            spec.width = va_arg(arguments, int);
            cursor++;
        }
        while(*cursor >= '0' && *cursor <= '9')
        {
            spec.width = spec.width * 10 + (*cursor - '0');
            cursor++;
        }
        if(*cursor == '.')
        {
            cursor++;
            spec.precision = 0;
            if(*cursor == '*')
            {
                spec.precision = va_arg(arguments, int);
                cursor++;
            }
            while(*cursor >= '0' && *cursor <= '9')
            {
                spec.precision = spec.precision * 10 + (*cursor - '0');
                cursor++;
            }
        }
        if(spec.left)
        {
            spec.pad = ' ';
        }

        /* 0: int, 1: long, 2: long long, 3: size_t */
        int size = 0;
        if(*cursor == 'l')
        {
            size = 1;
            cursor++;
            if(*cursor == 'l')
            {
                size = 2;
                cursor++;
            }
        }
        else if(*cursor == 'z')
        {
            size = 3;
            cursor++;
        }

        switch(*cursor)
        {
            case 'c':
            {
                char c = (char)va_arg(arguments, int);
                put_field(sink, &spec, "", &c, 1);
                break;
            }
            case 's':
            {
                const char *string = va_arg(arguments, const char *);
                if(string == NULL)
                {
                    string = "(null)";
                }
                int length = 0;
                while(string[length] != '\0' && (spec.precision < 0 || length < spec.precision))
                {
                    length++;
                }
                put_field(sink, &spec, "", string, length);
                break;
            }
            case 'd':
            case 'i':
            {
                int64_t value = size == 0 ? va_arg(arguments, int)
                    : size == 1 ? va_arg(arguments, long)
                    : size == 2 ? va_arg(arguments, long long)
                    : (int64_t)va_arg(arguments, size_t);
                /* Through unsigned: negating INT64_MIN overflows */
                put_number(sink, &spec, value < 0 ? -(uint64_t)value : (uint64_t)value, value < 0, 10, false);
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            {
                uint64_t value = size == 0 ? va_arg(arguments, unsigned int)
                    : size == 1 ? va_arg(arguments, unsigned long)
                    : size == 2 ? va_arg(arguments, unsigned long long)
                    : va_arg(arguments, size_t);
                put_number(sink, &spec, value, false, *cursor == 'u' ? 10 : 16, *cursor == 'X');
                break;
            }
            case 'p':
            {
                struct spec pointer = { .left = false, .alternate = true, .pad = '0', .width = 18, .precision = -1 };
                put_number(sink, &pointer, (uintptr_t)va_arg(arguments, void *), false, 16, false);
                break;
            }
            case '%':
                sink->put(sink, '%');
                break;
            case '\0':
                return;
            default:
                /* Unknown conversion: print it as is, so the mistake is visible in the log */
                sink->put(sink, '%');
                sink->put(sink, *cursor);
                break;
        }
    }
}

static void print_unlocked(const char *text, va_list arguments)
{
    struct sink sink = { .put = put_serial };
    format(&sink, text, arguments);
}

void kprintf_panic(const char *text, ...)
{
    va_list arguments;
    va_start(arguments, text);
    print_unlocked(text, arguments);
    va_end(arguments);
}

void kvprintf(const char *text, va_list arguments)
{
    spinlock_lock(&print_lock);
    print_unlocked(text, arguments);
    spinlock_unlock(&print_lock);
}

void kprintf(const char *text, ...)
{
    va_list arguments;
    va_start(arguments, text);
    kvprintf(text, arguments);
    va_end(arguments);
}

size_t kvsnprintf(char *buffer, size_t capacity, const char *text, va_list arguments)
{
    struct sink sink = { .put = put_buffer, .buffer = buffer, .capacity = capacity };
    format(&sink, text, arguments);
    if(capacity > 0)
    {
        buffer[sink.length < capacity ? sink.length : capacity - 1] = '\0';
    }
    return sink.length;
}

size_t ksnprintf(char *buffer, size_t capacity, const char *text, ...)
{
    va_list arguments;
    va_start(arguments, text);
    size_t length = kvsnprintf(buffer, capacity, text, arguments);
    va_end(arguments);
    return length;
}

void panic(const char *text, ...)
{
    kprintf_panic("\nPANIC: ");
    va_list arguments;
    va_start(arguments, text);
    print_unlocked(text, arguments);
    va_end(arguments);
    kprintf_panic("\n");
    cpu_halt_forever();
}
