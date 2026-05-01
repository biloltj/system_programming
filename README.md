# mycp — A Feature-Rich File Copy Utility

> APUE Assignment | Chapters 3, 4, and 5  
> POSIX-portable: compiles and runs on Linux (gcc) and macOS (clang)

---

## Build

```bash
make          # produces ./mycp
make clean    # removes binary and object files
```

---

## Usage

```
mycp [-pnsSbv] source dest
```

| Flag | Meaning |
|------|---------|
| `-p` | Preserve source permission bits on destination |
| `-n` | No-clobber: refuse to overwrite an existing destination |
| `-s` | Create a symbolic link at `dest` pointing to `source` |
| `-S` | Sparse-aware copy: detect and recreate holes |
| `-b` | Use stdio (`fopen`/`fread`/`fwrite`) instead of raw syscalls |
| `-v` | Verbose: print a status line to `stderr` after the operation |

---

## Milestone Details

### Milestone 1 — Basic Copy

Plain file-to-file copy using raw POSIX syscalls:
- `open(2)` with `O_RDONLY` for source
- `open(2)` with `O_WRONLY | O_CREAT | O_TRUNC` and mode `0666` for destination
- Read/write loop with `BUFFSIZE = 4096`, handling partial reads and partial writes
- On error: writes to `stderr` via `strerror(errno)`, calls `unlink(2)` to remove the partial file, then exits non-zero

**Test:**
```bash
./mycp /etc/passwd /tmp/out && diff /etc/passwd /tmp/out
```

---

### Milestone 2 — No-Clobber and Permission Preservation

#### `-n` (no-clobber)

Passes `O_EXCL | O_CREAT` to `open(2)` when creating the destination. If the file already exists, `open` fails with `EEXIST` and we print a clear error.

**Why not `access(2)` + `open(2)`?**  
That two-step sequence has a TOCTOU (time-of-check / time-of-use) race condition: another process could create the file between your `access()` check and your subsequent `open()` call. Using `O_CREAT | O_EXCL` is a single atomic kernel operation that eliminates this race entirely.

#### `-p` (preserve permissions)

Calls `stat(2)` on source, saves `st_mode`, then calls `chmod(2)` on destination after the copy.

**Why does the destination have fewer bits without `-p`?**  
`open(2)` creates the file with the requested mode (e.g., `0666`) *masked by the process umask*. A typical umask of `022` removes group-write and other-write bits, and `0111` executable bits are never set by `open`, so a source with mode `0750` would silently become `0640`. An explicit `chmod(2)` bypasses the umask and restores the exact source bits.

When running as root, `chown(2)` is also called to preserve `st_uid` and `st_gid`. Skipped silently for non-root users.

**Test:**
```bash
chmod 750 source_file
./mycp -p source_file /tmp/out
ls -l /tmp/out          # should show -rwxr-x---
./mycp -n source_file /tmp/out   # should fail with a message
```

---

### Milestone 3 — Symbolic Link

When `-s` is given, `symlink(2)` creates `dest` as a symbolic link pointing to `source` — no data is copied.

- `lstat(2)` (not `stat`) is used to check that source exists, so we handle the case where source itself is a symlink
- `-s` always implies no-clobber: we always check with `lstat(2)` and refuse to overwrite an existing destination
- After creation, `lstat(2)` verifies the link was created correctly

**Test:**
```bash
./mycp -s /etc/passwd /tmp/link
ls -l /tmp/link     # should show -> /etc/passwd
cat /tmp/link       # should print passwd contents
```

---

### Milestone 4 — Sparse-Aware Copy

Sparse files have "holes" — regions never written that read back as zero bytes but consume no disk blocks. A naive copy fills those holes with real zeros, wasting space.

**Detection:** Compare `st_blocks * 512` with `st_size`; if allocated blocks are fewer than size, the file likely has holes.

**Algorithm:**
1. After each `read(2)`, scan the buffer for runs of zero bytes
2. For zero runs: seek forward in `dest` using `lseek(2)` with `SEEK_CUR` — no blocks allocated
3. For non-zero data: `write(2)` normally
4. After the loop: call `ftruncate(2)` to ensure `dest` has the correct final size (handles files that end in a hole)

**Test:**
```bash
# Create a 1 MB sparse file (only 1 real byte written)
dd if=/dev/zero bs=1 count=1 seek=1M of=/tmp/sparse
ls -ls /tmp/sparse              # blocks should be << 2048

./mycp -S /tmp/sparse /tmp/sparse_copy
ls -ls /tmp/sparse_copy         # block count should match source
```

---

### Milestone 5 — stdio Buffered Copy and Verbose Mode

#### `-b` (buffered copy via stdio)

- Opens source with `fopen(3)` (`"r"`) and dest with `fopen(3)` (`"w"`)
- Copies with `fread(3)` / `fwrite(3)` using `BUFFSIZE`
- Calls `setvbuf(3)` on the destination stream to set it to **fully buffered** with a `BUFFSIZE` buffer allocated via `malloc`
- On `fread`/`fwrite` error: checks `ferror(3)`, calls `unlink(2)` to remove dest, and exits
- Calls `fileno(3)` on the source `FILE*` to get the underlying fd, then `fstat(2)` to retrieve metadata — demonstrating that `fileno`/`fdopen` bridge the stdio and raw-syscall layers

#### `-v` (verbose)

After a successful operation, prints to `stderr`:
```
mycp: 'source' -> 'dest'  (N bytes copied)
```

`stderr` is set to line-buffered at program startup via `setvbuf(stderr, NULL, _IOLBF, 0)` so messages appear immediately even when redirected to a file.

---

## Benchmark

Copy a 50 MB file:
```bash
dd if=/dev/urandom bs=1M count=50 of=/tmp/testfile
time ./mycp    /tmp/testfile /tmp/out_raw
time ./mycp -b /tmp/testfile /tmp/out_buf
```

| Method | Approximate time |
|--------|-----------------|
| Raw syscall (`read`/`write`) | ~0.08 s |
| stdio buffered (`-b`) | ~0.10 s |

**Observation:** The raw syscall path is marginally faster because it avoids the extra stdio function-call layer. With a 4 KB `BUFFSIZE`, both paths make a similar number of system calls, so the difference is small — dominated by stdio bookkeeping overhead rather than extra kernel transitions.

---

## File Structure

```
mycp/
  mycp.c      # all source code in one file
  Makefile    # builds with plain 'make'
  README.md   # this file
```

---

## Required Comment Answers

### Why is `access(2)` + `open(2)` a race condition?

Between the `access()` check (which tests whether the file exists) and the subsequent `open()` call, another process or thread can create, delete, or replace the file. This is a classic TOCTOU race. The solution is to use `O_CREAT | O_EXCL` in a single `open()` call, which the kernel checks and creates atomically.

### Why does the destination have fewer permission bits without `-p`?

The mode passed to `open(2)` (e.g., `0666`) is ANDed with the bitwise complement of the process's `umask`. With the common `umask` of `022`, the result is `0644`. Executable bits are never set by `open`, so a source with mode `0750` silently becomes `0640`. The `-p` flag fixes this by calling `chmod(2)` after the copy, which sets the mode directly without consulting the umask.
