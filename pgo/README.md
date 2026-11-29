# Profile-guided optimisation profile

`kyty-<commit>.profdata` is the merged LLVM profile that Windows clang-cl builds use by default
(`KYTY_PGO=use`, see `CMakeLists.txt`). `-DKYTY_PGO=OFF` builds without it. Other platforms and compilers
default to OFF.

Code changed since the training run only loses its counts: clang ignores the profile of a function whose
control flow changed (hash mismatch) and compiles functions it has no record for as without PGO. The build
never fails or produces different results because of a stale profile; it only gets less of the gain.

Known limit: clang names functions in anonymous namespaces with a hash of the source file's absolute path,
so those functions (about 13 % of the current profile's counts) only get their counts in a checkout at the
training path. Everything else matches in any checkout.

## Refresh

Refresh after large CPU-side changes (command processor, renderer, shader translation, memory paths), or
about every few weeks of merges.

1. Configure a new build directory with `-DKYTY_PGO=instrument` (same flags as the release build otherwise)
   and build it.
2. Play one session per training scenario with that build: a few minutes of steady, GPU-heavy gameplay
   each (the current profile: a race in one title and a level in another). Each session writes
   `default_<id>.profraw` in the working directory when its window closes (`LLVM_PROFILE_FILE` overrides
   the name).
3. Merge with the `llvm-profdata` of the same clang (Visual Studio: `VC\Tools\Llvm\x64\bin`):
   `llvm-profdata merge -o pgo/kyty-<commit>.profdata <session>.profraw ...`
4. Point `kyty_pgo_checked_in` in `CMakeLists.txt` at the new file and delete the old one. The new name
   changes the compile command, so every object is rebuilt with the new counts.
