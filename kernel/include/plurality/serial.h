#pragma once

#include <stddef.h>

/* COM1 serial port: the kernel log. QEMU connects it to the terminal (-serial stdio) */

void serial_init(void);
void serial_write_char(char c);
void serial_write(const char *text, size_t length);
