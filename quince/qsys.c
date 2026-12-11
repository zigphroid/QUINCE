/* quince/qsys.c: the SDK calls sys_quince.c needs, as real functions
 * (quince/qsys.h says why). QUINCE's own (M1).
 *
 * The one file of Quake's side that includes pectin.h. The C library
 * id's files call (malloc, fopen, strtol and the rest) is pectinos's
 * sdk/compat (COMPAT(3)) since 2026-12-10; this file was qlibc.c, which
 * had QUINCE's own of those too.
 */
#include <pectin.h>
#include "qsys.h"

int qsys_open(const char *path, int mode) { return open(path, mode); }
int qsys_read(int h, void *buf, unsigned n) { return read(h, buf, n); }
int qsys_write(int h, const void *buf, unsigned n) { return write(h, buf, n); }
int qsys_close(int h) { return close(h); }
int qsys_lseek(int h, int off, int whence) { return lseek(h, off, whence); }
int qsys_mkdir(const char *path) { return mkdir(path); }
int qsys_unlink(const char *path) { return unlink(path); }
void *qsys_alloc(unsigned n) { return mem_alloc(n); }
unsigned qsys_largest(void) { return mem_largest(); }
unsigned qsys_ticks_ms(void) { return ticks_ms(); }
