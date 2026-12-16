# llama.cpp Upstream Patches

This directory holds ordered patches (`0001-*.patch`, `0002-*.patch`, ...) applied on top of `llama.cpp` pinned at tag **`v1.1.1`** (`1579b0254`).

Patches are applied idempotently at CMake configure/fetch time via `cmake/apply_patches.cmake` without modifying `../llama.cpp_upstream`.

## Generating a new patch

From `../llama.cpp_upstream` (branched from `v1.1.1`):

```bash
git diff v1.1.1 > ../ciel/patches/0001-description.patch
```
