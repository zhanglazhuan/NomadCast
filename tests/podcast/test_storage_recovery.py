"""Production audio/remux recovery with filesystem fault injection."""
from pathlib import Path
import tempfile
from host_support import prepare, compile_run

with tempfile.TemporaryDirectory(prefix="nomadcast-storage-") as directory:
    work = Path(directory)
    prepare(work)
    compile_run(work, "audio_test", r'''

#include "host.h"
#include <assert.h>
#include "mp4_remux.c"
static int calls;
static bool cancel(void *ctx) { (void)ctx; return ++calls < 2; }
int main(void) {
    FILE *f = fopen("source.aac", "wb"); assert(f);
    unsigned char header[7], payload[100] = {0};
    adts_header(header, 1, 4, 2, 107);
    for (int i = 0; i < 100; ++i) { fwrite(header, 1, 7, f); fwrite(payload, 1, 100, f); }
    fclose(f);
    assert(aac_file_probe("source.aac", NULL));
    assert(mp4_copy_file("source.aac", "complete.aac", NULL, NULL));
    assert(audio_file_commit_status("complete.aac") == 1);
    // Cancellation leaves an explicit, synced incomplete checkpoint.
    assert(!mp4_copy_file("source.aac", "cancelled.aac", cancel, NULL));
    assert(audio_file_commit_status("cancelled.aac") == -1);
    // A nonempty valid ADTS prefix is not a completed download.
    assert(aac_file_probe("cancelled.aac", NULL) == false || audio_file_commit_status("cancelled.aac") < 0);
    f = fopen("complete.aac", "wb"); fwrite(header, 1, 7, f); fclose(f);
    assert(audio_file_commit_status("complete.aac") == -1);
    f = fopen("complete.aac.commit", "wb"); fputs("NC-AU", f); fclose(f);
    assert(audio_file_commit_status("complete.aac") == -1);
    assert(audio_file_commit_status("source.aac") == 0); // legacy file
    puts("Audio recovery passed: committed length, cancellation, truncated data/checkpoint, legacy files");
    return 0;
}

''', [])
