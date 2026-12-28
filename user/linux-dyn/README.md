# Prebuilt Linux AArch64 binaries

These programs are compiled with stock `gcc` in a Debian arm64 container,
or copied from Debian packages. They request `/lib/ld-linux-aarch64.so.1`
and `libc.so.6`. DaveOS redirects those names to `ld-daveos.so` and
`libcdaveos.so`.

- `linux_hello_pie` / `linux_hello_nopie`: `puts` and exit
- `linux_dirent_sig`: `opendir`/`readdir` and `sigaction`
- `linux_threads`: `pthread_create`, `__thread` TLS, and `printf`
- `linux_cat`: Debian coreutils `cat` (prebuilt, `libc.so.6` only)
- `bash`: Debian bash 5.2, installed as `/bin/bash`
- `libtinfo.so.6`: Debian ncurses terminfo library used by bash
- `terminfo/`: terminal descriptions installed under `/lib/terminfo` and
  `/usr/share/terminfo`

Rebuild the gcc tests:

```
./user/linux-dyn/build.sh
```

Refresh the Debian `cat` binary:

```
./user/linux-dyn/fetch_cat.sh
python3 tools/check_linux_imports.py user/linux-dyn/linux_cat
```

Refresh Debian bash:

```
./user/linux-dyn/fetch_bash.sh
python3 tools/check_linux_imports.py user/linux-dyn/bash user/linux-dyn/libtinfo.so.6
```

Refresh Debian Chromium (tree is gitignored; enable `pkg_chromium` to pack it):

```
./user/linux-dyn/fetch_chromium.sh
python3 tools/check_linux_imports.py \
  --export-lib-dir user/linux-dyn/chromium/lib \
  user/linux-dyn/chromium/usr/lib/chromium/chromium
```
