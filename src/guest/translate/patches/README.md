# Linux ARM64 Translation (Dynarmic Patch)

Apply [0001-artlet-direct-host-memory.patch](0001-artlet-direct-host-memory.patch) to a clean Dynarmic 6.7.0 checkout at commit `a46601580d5512d324104f985b5f0209dc980ddc`. The patch adds Artlet's direct host-memory backend and per-thread startup adjustments. Rebuild Dynarmic and relink `libartlet_nb.so` whenever this patch changes.

From the Artlet repository root:

```sh
patch_file="$PWD/src/guest/translate/patches/0001-artlet-direct-host-memory.patch"
git -C "$DYNARMIC_SRC" apply --check "$patch_file"
git -C "$DYNARMIC_SRC" apply "$patch_file"

cmake -S "$DYNARMIC_SRC" -B "$DYNARMIC_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DDYNARMIC_FRONTENDS=A64 -DDYNARMIC_TESTS=OFF \
    -DCMAKE_INSTALL_PREFIX="$DYNARMIC_PREFIX"
cmake --build "$DYNARMIC_BUILD"
cmake --install "$DYNARMIC_BUILD"

cmake -S . -B "$ARTLET_BUILD" -DARTLET_ENABLE_ARM64_TRANSLATION=ON \
    -Ddynarmic_DIR="$DYNARMIC_PREFIX/lib/cmake/dynarmic"
cmake --build "$ARTLET_BUILD"
ctest --test-dir "$ARTLET_BUILD" -R artlet_translate_tests --output-on-failure
```

Each A64 JIT instance reserves its 16 MiB dispatch address range lazily; Linux commits pages on first touch and releases them on full cache flush (compare RSS rather than virtual size when profiling memory). The direct mirrored fastmem path elides unused callback stubs while retaining slow-path fallbacks for checked addresses and page tables.
