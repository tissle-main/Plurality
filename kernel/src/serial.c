#include <plurality/io.h>
#include <plurality/serial.h>

enum
{
    COM1 = 0x3F8,

    /* Registers, offsets from the base port */
    DATA = 0,
    INTERRUPT_ENABLE = 1,
    DIVISOR_LOW = 0,
    DIVISOR_HIGH = 1,
    FIFO_CONTROL = 2,
    LINE_CONTROL = 3,
    MODEM_CONTROL = 4,
    LINE_STATUS = 5,

    LINE_STATUS_TRANSMIT_EMPTY = 0x20,
};

void serial_init(void)
{
    outb(COM1 + INTERRUPT_ENABLE, 0x00);
    outb(COM1 + LINE_CONTROL, 0x80);    /* DLAB: the next two writes set the divisor */
    outb(COM1 + DIVISOR_LOW, 0x01);     /* 115200 baud */
    outb(COM1 + DIVISOR_HIGH, 0x00);
    outb(COM1 + LINE_CONTROL, 0x03);    /* 8 bits, no parity, one stop bit */
    outb(COM1 + FIFO_CONTROL, 0xC7);    /* FIFO on, cleared, 14-byte threshold */
    outb(COM1 + MODEM_CONTROL, 0x03);   /* DTR, RTS */
}

void serial_write_char(char c)
{
    if(c == '\n')
    {
        serial_write_char('\r');
    }
    while((inb(COM1 + LINE_STATUS) & LINE_STATUS_TRANSMIT_EMPTY) == 0)
    {
        cpu_pause();
    }
    outb(COM1 + DATA, (uint8_t)c);
}

void serial_write(const char *text, size_t length)
{
    for(size_t index = 0; index < length; index++)
    {
        serial_write_char(text[index]);
    }
}
