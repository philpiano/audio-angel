/* Hand-written stand-in for libsamplerate's CMake-generated config.h.
** Only the settings the vendored sources read. Built with -DHAVE_CONFIG_H. */

#define PACKAGE "libsamplerate"
#define VERSION "0.2.2"

#define HAVE_STDBOOL_H 1

/* Only the fastest sinc converter's coefficient table is vendored. */
#define ENABLE_SINC_FAST_CONVERTER 1

#define CPU_CLIPS_NEGATIVE 0
#define CPU_CLIPS_POSITIVE 0
#define CPU_IS_BIG_ENDIAN 0
