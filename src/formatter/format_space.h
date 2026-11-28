#ifndef RUPA_FORMATTER_SPACE_H
#define RUPA_FORMATTER_SPACE_H

#include <rupa.h>

/*
 * format_space.h — kontrak internal normalisasi spasi antar-token.
 *
 * Formatter Rupa berbasis source (bukan regenerasi AST), jadi spasi di
 * dalam baris tidak pernah dinormalkan oleh pass indentasi. Unit ini
 * menambahkan aturan kanonik: satu spasi di sekitar operator biner, satu
 * spasi setelah koma/titik dua, tanpa spasi di dalam `(...)`/`[...]` dan
 * di sekitar `.`. String, komentar, dan indentasi awal baris tidak
 * disentuh.
 */

/* Normalisasi spasi seluruh source (per baris). Hasil malloc; pemanggil
 * yang free. NULL bila alokasi gagal. */
char *fmtNormalizeSpaces(const char *src, size_t len, size_t *outLen);

#endif /* RUPA_FORMATTER_SPACE_H */
