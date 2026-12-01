# Gap fill

Apple's source release is missing a few pieces that the Lisa system needs.
Everything in this folder is our own work, written to fill those gaps. Each
file states what it replaces and what its behavior is based on.

| File | Replaces | Based on |
|---|---|---|
| `LIBPL/LIBPL-PASLIB.TEXT` | The empty unit PASLIB of `iospaslib.obj` | The unit list in Apple's library file |
| `LIBPL/LIBPL-PASMEM.TEXT` | `%_MEMAV`, `%_HEAPRES` | Apple's `libpl-PASLIBDOC` (section 9) and `libpl-PASHEAP` |
| `LIBPL/LIBPL-PWRII.TEXT` | `%I_PWRII` (integer power) | The calling interface of Apple's library routine |
