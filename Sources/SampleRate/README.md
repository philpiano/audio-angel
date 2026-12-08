# libsamplerate (vendored)

Unmodified source from https://github.com/libsndfile/libsamplerate at commit
`0844c208f683527c08ea8a80acc13b398aa9c8bf` (2026-08-13). BSD 2-clause, see `COPYING`.

Only what Audio Angel uses is copied: the library core, the fastest sinc
converter (`fastest_coeffs.h`), and the linear / zero-order-hold converters
that `samplerate.c` links against. `config.h` is hand-written (upstream
generates it with CMake). Built with:

    -DHAVE_CONFIG_H -DNDEBUG

Real-time use: `src_new` allocates, so it is only ever called off the audio
thread. `src_process`, `src_reset` and `src_set_ratio` do not allocate, lock or
print. The sinc converter copies as much input as its internal buffer holds, so
the caller (`Sources/RouterCore/asrc.c`) feeds it in small rations to keep the
amount of audio hidden inside the converter small and constant.
