/*
 * ps3recomp - a host sound file in place of an ATRAC3plus track (cellAtrac's stand-ins)
 *
 * A port gives a title its own music in an open format: the title gets a stand-in track (an .at3 header of the right
 * length with no audio, cellAtrac.c), and the stand-in names a file, which this reads, at the stand-in's rate and
 * channels, wherever the title's decode asks. WAV (16-, 24- or 32-bit PCM or 32-bit float, any rate from 8 to 384 kHz,
 * mono to 8 channels: the first two are kept, mono plays on both) is read directly. FLAC, Ogg Vorbis, Opus and any other sound FFmpeg
 * reads go through its readers when the runtime has them (ffmpeg_runtime.h); without them such a file opens as
 * silence, with a line saying so.
 */
#ifndef PS3RECOMP_ATRAC_HOST_H
#define PS3RECOMP_ATRAC_HOST_H

#include "ps3emu/ps3types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AtracHost AtracHost;

/* The file at a guest path (/dev_bdvd/... or /app_home/..., through the same file layers as the title's own opens:
 * its update, then mods), read at `rate` Hz. NULL when it can't be read (logged once). */
AtracHost* atrac_host_open(const char* guest_path, u32 rate);

/* n samples from sample `first` on (the file's first sample is 0, at the open's rate), into l and r. Before the
 * start and past the end: silence. */
void atrac_host_read(AtracHost* h, s64 first, u32 n, float* l, float* r);

/* The file's length in samples at the open's rate. */
s64 atrac_host_length(const AtracHost* h);

void atrac_host_close(AtracHost* h);

/* The host path a guest path names (atrac_host_open's), into out. 0 when the path isn't below the game's folder. */
int atrac_host_path(const char* guest_path, char* out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
