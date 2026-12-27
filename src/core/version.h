#ifndef ABS_VERSION_H
#define ABS_VERSION_H

/*
 * Print it with %s, never as a part of a longer literal: PB Community Market
 * finds the installed version as a string of its own in the program, and the
 * linker would fold it into the end of the longer one.
 */
#define ABS_CLIENT_VERSION "1.2.1"

/*
 * Human-readable one-liner for the settings, e.g. "AudioPocketShelf 1.2.1 (build 1421)".
 *
 * The build stamp comes from -DABS_BUILD_ID at compile time and exists so a
 * glance at the device answers "is this the build I just deployed?" -- over
 * USB that is otherwise guesswork.
 */
const char *abs_version_string(void);

#endif /* ABS_VERSION_H */
