/* lib/qrand.h: Quake's rand and srand are lib/qrand.c's, by these names.
 * QUINCE's own.
 *
 * Both builds must make the same random choices (lib/qrand.c says why),
 * and C's names are taken on both: the PC's libc and the board's
 * sdk/compat each define rand and srand. So id's calls go to qrand and
 * qsrand instead (lib/qproto.h includes this, after quakedef.h's
 * <stdlib.h>), and neither library's is used.
 */
#ifndef QUINCE_QRAND_H
#define QUINCE_QRAND_H

int qrand(void);
void qsrand(unsigned seed);
#define rand qrand
#define srand qsrand

#endif
