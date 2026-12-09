/* Music the library doesn't know, found in the library folder (kithcore/library_tidy.h): the
 * tidy service runs while a library is open (from devices_start() to devices_stop()), and
 * when it finds such music this asks "Import N releases in the library folder?". Import
 * starts an import of those files on the Import page, which moves them into place; Not Now
 * leaves them, to be asked about again later. Not for the demo library. Main thread only. */
#ifndef KITHSONG_TIDY_PROMPT_H
#define KITHSONG_TIDY_PROMPT_H

#include "app.h"

void tidy_prompt_start(app *a);
/* Stops the service and closes the question if it's up. */
void tidy_prompt_stop(void);

#endif
