/* Opening a zip for miniz's reader from an mc_zip_source (unzip.h): a path, read through a
 * FILE * from mc_fopen so UTF-8 paths work on Windows, or a descriptor, read with pread(). For
 * the core's own zip readers (unzip.c, library_archive.c); it needs miniz.h. */
#ifndef MC_TAGGER_ZIP_READER_H
#define MC_TAGGER_ZIP_READER_H

#include <stdio.h>

#include "kithcore/kithcore.h"
#include "miniz.h"
#include "tagger/unzip.h"

typedef struct mc_zip_reader {
  mz_zip_archive z;
  FILE *f;         /* a path's */
  int fd;          /* a descriptor's (the caller's), else -1 */
  int read_failed; /* reading the descriptor failed (not a regular file, an I/O error) */
} mc_zip_reader;

/* Opens src's zip into r->z: MC_OK, MC_ERR_IO if the file can't be opened or read (a
 * descriptor that isn't of a file it can seek in, such as a pipe), MC_ERR_FORMAT if it isn't a
 * zip, MC_ERR_UNIMPLEMENTED for a descriptor on Windows. r is the caller's, and needs
 * mc_zip_reader_close() only after MC_OK. */
mc_status mc_zip_reader_open(mc_zip_reader *r, const mc_zip_source *src);

void mc_zip_reader_close(mc_zip_reader *r);

#endif
