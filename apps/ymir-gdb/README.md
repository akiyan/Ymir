# Headless GDB frontend

`ymir-gdb` exposes the master SH-2 to GDB over a child process's stdin/stdout. It does not open a socket or require the SDL frontend. This optional target currently requires a POSIX host.

```sh
cmake -S . -B build/gdb -DYmir_LIBRARY_ONLY=ON -DYmir_ENABLE_GDB=ON \
    -DYmir_ENABLE_DEVLOG=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=TRUE
cmake --build build/gdb --target ymir-gdb
```

Use a GDB build with SuperH support (such as `gdb-multiarch`). This smoke test uses the built-in IPL; no BIOS or disc is needed:

```sh
gdb-multiarch -nx -batch \
    -ex 'set architecture sh2' -ex 'set endian big' \
    -ex 'target remote | exec ./build/gdb/apps/ymir-gdb/ymir-gdb' \
    -ex 'info registers pc r15' -ex 'x/4bx $pc' \
    -ex stepi -ex 'info registers pc r0' -ex detach
```

The initial PC is `0x20000200`, R15 is `0x06008000`, and the four bytes at the initial PC are `90 06 40 0e`. After `stepi`, PC is `0x20000202` and R0 is `0xf0`.

For a disc boot, append `--bios '/path/to/bios.bin' --disc '/path/to/game.cue'` to the command after `target remote | exec`. The emulator starts paused at reset. With a supplied BIOS it starts as an initialized console, so there is no first-boot clock prompt to dismiss. Use `break *ADDRESS` and `continue` to run to a master SH-2 address, or Ctrl-C to interrupt. GDB's memory and register writes, watchpoints, and slave SH-2 inspection are not supported. The child exits on detach or pipe closure. Diagnostic output goes to stderr.
