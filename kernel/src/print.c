#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plurality/io.h>
#include <plurality/print.h>
#include <plurality/serial.h>

static void write_unsigned(uint64_t value, unsigned base, bool upper, int width, char pad)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buffer[64];
    int length = 0;
    do
    {
        buffer[length++] = digits[value % base];
        value /= base;
    }
    while(value != 0);
    for(int filler = length; filler < width; filler++)
    {
        serial_write_char(pad);
    }
    while(length > 0)
    {
        serial_write_char(buffer[--length]);
    }
}

static void write_signed(int64_t value, int width, char pad)
{
    if(value < 0)
    {
        serial_write_char('-');
        /* Through unsigned: negating INT64_MIN overflows */
        write_unsigned(-(uint64_t)value, 10, false, width > 0 ? width - 1 : 0, pad);
        return;
    }
    write_unsigned((uint64_t)value, 10, false, width, pad);
}

void kvprintf(const char *format, va_list arguments)
{
    for(const char *cursor = format; *cursor != '\0'; cursor++)
    {
        if(*cursor != '%')
        {
            serial_write_char(*cursor);
            continue;
        }
        cursor++;

        char pad = ' ';
        if(*cursor == '0')
        {
            pad = '0';
            cursor++;
        }
        int width = 0;
        while(*cursor >= '0' && *cursor <= '9')
        {
            width = width * 10 + (*cursor - '0');
            cursor++;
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
                serial_write_char((char)va_arg(arguments, int));
                break;
            case 's':
            {
                const char *text = va_arg(arguments, const char *);
                for(text = text != NULL ? text : "(null)"; *text != '\0'; text++)
                {
                    serial_write_char(*text);
                }
                break;
            }
            case 'd':
            case 'i':
            {
                int64_t value = size == 0 ? va_arg(arguments, int)
                    : size == 1 ? va_arg(arguments, long)
                    : size == 2 ? va_arg(arguments, long long)
                    : (int64_t)va_arg(arguments, size_t);
                write_signed(value, width, pad);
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
                write_unsigned(value, *cursor == 'u' ? 10 : 16, *cursor == 'X', width, pad);
                break;
            }
            case 'p':
                serial_write("0x", 2);
                write_unsigned((uintptr_t)va_arg(arguments, void *), 16, false, 16, '0');
                break;
            case '%':
                serial_write_char('%');
                break;
            case '\0':
                return;
            default:
                /* Unknown conversion: print it as is, so the mistake is visible in the log */
                serial_write_char('%');
                serial_write_char(*cursor);
                break;
        }
    }
}

void kprintf(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    kvprintf(format, arguments);
    va_end(arguments);
}

void panic(const char *format, ...)
{
    kprintf("\nPANIC: ");
    va_list arguments;
    va_start(arguments, format);
    kvprintf(format, arguments);
    va_end(arguments);
    kprintf("\n");
    cpu_halt_forever();
}
