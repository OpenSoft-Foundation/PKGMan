# pkgman

`pkgman` is the native, freestanding package manager module for UCS. It is a
C port of [Auro](https://github.com/EliCJonas/auro) 1.6.1 adapted to UCShell
and the UCS read-only system partition.

The module lives in its own repository and is consumed by the UCS kernel build
through the `PKGMAN_DIR` make variable (default: `../pkgman`):

```sh
make -C /path/to/UCS-kernel image PKGMAN_DIR=/path/to/pkgman
```

UCS includes `kernel/include` from this repository and compiles
`kernel/pkgman.c` into the kernel, where UCShell exposes it as the `pkgman`
shell command.

## Layout

```
kernel/pkgman.c             native package manager implementation
kernel/include/ucs/pkgman.h public entry point (`pkgman_main`)
```

## Supported commands

`install`, `remove`, `get`, `load`, `repo`, `add-repo`, `remove-repo`,
`fixperms`, `update`, `list`, `help`, and `--version`, plus the global
`--insecure`/`-I` option. See `pkgman help` in UCShell.

- `.keg`/`.aro` archives use Auro's uncompressed (`ZIP_STORED`) ZIP layout and
  are read from the UCS system partition.
- `.ikeg`/`.iaro` JSON descriptors use the UCS JSON reader and support SHA-256
  checksum verification and dependency checks.
- Installed manifests and repository configuration live in the kernel heap
  until UCS has a writable filesystem.
- Network-dependent commands report that networking is unavailable until UCS
  gains a network stack. Offline descriptors may reference files on the system
  partition.

## Credits

Ported from [Auro](https://github.com/EliCJonas/auro) by Eli Jonas (MIT
License). The original license notice is preserved in `kernel/pkgman.c` and
in `LICENSE`.
