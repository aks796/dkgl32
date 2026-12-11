/* config.h -- the port settings dkgl's sources read (dkgl_config.h) */
#ifndef DKGL_PORT_CONFIG_H
#define DKGL_PORT_CONFIG_H

#include "dkgl_config.h"

/* log, show the error applet and exit (dkgl_port.c) */
void dkgl_fatal_error(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
#define fatal_error dkgl_fatal_error

#endif
