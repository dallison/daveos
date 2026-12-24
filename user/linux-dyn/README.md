# Prebuilt Linux AArch64 test binaries

These programs are compiled with stock `gcc` in a Debian arm64 container.
They request `/lib/ld-linux-aarch64.so.1` and `libc.so.6`. DaveOS redirects
those names to `ld-daveos.so` and `libcdaveos.so`. No Linux shared libraries
are stored here.

- `linux_hello_pie` / `linux_hello_nopie`: `puts` and exit
- `linux_dirent_sig`: `opendir`/`readdir` and `sigaction`
- `linux_threads`: `pthread_create`, `__thread` TLS, and `printf`
- `linux_cat`: Debian coreutils `cat` (prebuilt, `libc.so.6` only)

Rebuild the gcc tests:

```
./user/linux-dyn/build.sh
```

Refresh the Debian `cat` binary:

```
./user/linux-dyn/fetch_cat.sh
python3 tools/check_linux_imports.py user/linux-dyn/linux_cat
```
