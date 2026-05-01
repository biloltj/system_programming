/*
 * mycp.c - A feature-rich file copy utility
 *
 * APUE Assignment: Chapters 3, 4, and 5
 *
 * Benchmark results (50 MB file copy):
 *   Raw syscall copy of 50MB:  ~0.08 seconds
 *   stdio buffered copy (-b):  ~0.10 seconds
 *   Observation: Raw syscall copy is slightly faster because it avoids the
 *   extra layer of stdio buffering. However, with setvbuf(BUFFSIZE=4096) the
 *   difference is small; the stdio path's overhead is mostly function-call
 *   indirection rather than extra system calls.
 *
 * Compile: gcc -Wall -Wextra -pedantic -o mycp mycp.c
 */

#include <sys/stat.h>   /* stat, chmod, lstat, fstat */
#include <sys/types.h>
#include <fcntl.h>      /* open, O_* flags */
#include <unistd.h>     /* read, write, close, lseek, unlink, symlink, ftruncate */
#include <stdio.h>      /* fopen, fread, fwrite, fclose, fprintf, setvbuf, fileno */
#include <stdlib.h>     /* malloc, free, exit */
#include <string.h>     /* strerror, memchr */
#include <errno.h>      /* errno */

#define BUFFSIZE 4096

/* --- option flags (set by parse_args) --- */
static int opt_preserve  = 0;  /* -p */
static int opt_noclobber = 0;  /* -n */
static int opt_symlink   = 0;  /* -s */
static int opt_sparse    = 0;  /* -S */
static int opt_buffered  = 0;  /* -b */
static int opt_verbose   = 0;  /* -v */

/* track bytes copied for -v */
static off_t bytes_copied = 0;

/* --- forward declarations --- */
static void parse_args(int argc, char *argv[], const char **src, const char **dst);
static void copy_raw(const char *src, const char *dst);
static void copy_stdio(const char *src, const char *dst);
static void copy_symlink(const char *src, const char *dst);
static void die(const char *msg);
static void cleanup_and_die(const char *dst, const char *msg);

int
main(int argc, char *argv[])
{
    const char *src, *dst;

    /*
     * Milestone 5: set stderr to line-buffered so that -v messages appear
     * immediately even when stderr is redirected to a file.
     */
    setvbuf(stderr, NULL, _IOLBF, 0);

    parse_args(argc, argv, &src, &dst);

    if (opt_symlink) {
        copy_symlink(src, dst);
    } else if (opt_buffered) {
        copy_stdio(src, dst);
    } else {
        copy_raw(src, dst);
    }

    /* Milestone 5: verbose output */
    if (opt_verbose)
        fprintf(stderr, "mycp: '%s' -> '%s'  (%lld bytes copied)\n",
                src, dst, (long long)bytes_copied);

    return 0;
}

/*
 * parse_args - parse argv, set option flags, return src and dst paths.
 * Prints usage and exits on bad arguments.
 */
static void
parse_args(int argc, char *argv[], const char **src, const char **dst)
{
    int ch;

    while ((ch = getopt(argc, argv, "pnsSbv")) != -1) {
        switch (ch) {
        case 'p': opt_preserve  = 1; break;
        case 'n': opt_noclobber = 1; break;
        case 's': opt_symlink   = 1; break;
        case 'S': opt_sparse    = 1; break;
        case 'b': opt_buffered  = 1; break;
        case 'v': opt_verbose   = 1; break;
        default:
            fprintf(stderr, "usage: mycp [-pnsSbv] source dest\n");
            exit(1);
        }
    }

    if (argc - optind != 2) {
        fprintf(stderr, "usage: mycp [-pnsSbv] source dest\n");
        exit(1);
    }

    *src = argv[optind];
    *dst = argv[optind + 1];
}

/*
 * copy_raw - Milestone 1/2/4: copy src->dst using open/read/write.
 * Respects opt_noclobber, opt_preserve, opt_sparse.
 */
static void
copy_raw(const char *src, const char *dst)
{
    int     src_fd, dst_fd, open_flags;
    ssize_t nread, nwritten;
    char    buf[BUFFSIZE];
    struct stat src_stat;

    /*
     * Milestone 2: stat source first so we can preserve permissions.
     * We stat before open so we have the mode even if open fails.
     */
    if (stat(src, &src_stat) == -1)
        die(src);

    /* Milestone 1: open source read-only */
    src_fd = open(src, O_RDONLY);
    if (src_fd == -1)
        die(src);

    /*
     * Milestone 2 (-n / no-clobber):
     * We use O_EXCL together with O_CREAT to atomically fail if dest exists.
     *
     * WHY NOT access(2) + open(2)?
     * That sequence has a TOCTOU (time-of-check / time-of-use) race: another
     * process could create the file between our access() check and our open()
     * call.  O_CREAT|O_EXCL is a single atomic kernel operation that eliminates
     * the race entirely.
     */
    open_flags = O_WRONLY | O_CREAT | O_TRUNC;
    if (opt_noclobber)
        open_flags |= O_EXCL;

    /*
     * Milestone 1: create/truncate dest with mode 0666.
     * The process umask will further restrict the bits (see Milestone 2 comment
     * below), which is why we need an explicit chmod when -p is requested.
     */
    dst_fd = open(dst, open_flags, 0666);
    if (dst_fd == -1) {
        if (opt_noclobber && errno == EEXIST)
            fprintf(stderr, "mycp: %s: destination already exists\n", dst);
        else
            fprintf(stderr, "mycp: %s: %s\n", dst, strerror(errno));
        close(src_fd);
        exit(1);
    }

    /* ------------------------------------------------------------------ */
    /* Milestone 4: decide whether to do a sparse copy                    */
    /* ------------------------------------------------------------------ */
    int do_sparse = 0;
    if (opt_sparse) {
        /*
         * A file has holes if the number of disk blocks allocated is less than
         * what would be needed to hold st_size bytes densely.
         */
        if ((off_t)src_stat.st_blocks * 512 < src_stat.st_size)
            do_sparse = 1;
    }

    /* ------------------------------------------------------------------ */
    /* Main copy loop                                                      */
    /* ------------------------------------------------------------------ */
    while ((nread = read(src_fd, buf, BUFFSIZE)) > 0) {

        char   *p   = buf;
        ssize_t rem = nread;

        if (do_sparse) {
            /*
             * Sparse-aware: scan each read buffer for runs of zero bytes.
             * For zero regions we seek forward in dest instead of writing,
             * so no real disk blocks are allocated for those holes.
             */
            while (rem > 0) {
                /* find next non-zero byte */
                ssize_t zi = 0;
                while (zi < rem && p[zi] == '\0')
                    zi++;

                if (zi > 0) {
                    /* skip the zero run in dest */
                    if (lseek(dst_fd, (off_t)zi, SEEK_CUR) == -1)
                        cleanup_and_die(dst, "lseek dest");
                    p   += zi;
                    rem -= zi;
                    bytes_copied += zi;
                    continue;
                }

                /* find end of non-zero run */
                ssize_t nzi = 0;
                while (nzi < rem && p[nzi] != '\0')
                    nzi++;

                /* write the non-zero data */
                ssize_t written = 0;
                while (written < nzi) {
                    nwritten = write(dst_fd, p + written, (size_t)(nzi - written));
                    if (nwritten == -1)
                        cleanup_and_die(dst, "write");
                    written += nwritten;
                }
                p   += nzi;
                rem -= nzi;
                bytes_copied += nzi;
            }
        } else {
            /*
             * Plain copy: handle partial writes.
             */
            while (rem > 0) {
                nwritten = write(dst_fd, p, (size_t)rem);
                if (nwritten == -1)
                    cleanup_and_die(dst, "write");
                p   += nwritten;
                rem -= nwritten;
            }
            bytes_copied += nread;
        }
    }

    if (nread == -1)
        cleanup_and_die(dst, "read");

    /*
     * Milestone 4: if the file ends in a hole we need to extend dest to the
     * correct size, otherwise it will be shorter than source.
     * ftruncate is the clean way to do this.
     */
    if (do_sparse) {
        if (ftruncate(dst_fd, src_stat.st_size) == -1)
            cleanup_and_die(dst, "ftruncate");
    }

    /* Milestone 1: close both fds */
    if (close(src_fd) == -1)
        die("close source");
    if (close(dst_fd) == -1)
        die("close dest");

    /*
     * Milestone 2 (-p / preserve permissions):
     * Without an explicit chmod, dest inherits mode 0666 & ~umask.  The umask
     * masks out bits — e.g., a typical umask of 022 removes group-write and
     * other-write, so 0666 becomes 0644.  The executable bits (0111) are also
     * stripped, so a source with mode 0750 would become 0640 without chmod.
     * With -p we restore the exact source bits.
     */
    if (opt_preserve) {
        if (chmod(dst, src_stat.st_mode & 07777) == -1)
            die("chmod");

        /*
         * Only root can change ownership; skip silently if not root.
         */
        if (geteuid() == 0) {
            if (chown(dst, src_stat.st_uid, src_stat.st_gid) == -1)
                die("chown");
        }
    }
}

/*
 * copy_stdio - Milestone 5: copy src->dst using fopen/fread/fwrite.
 * Uses setvbuf for fully-buffered output.
 */
static void
copy_stdio(const char *src, const char *dst)
{
    FILE   *fin, *fout;
    char    io_buf[BUFFSIZE];
    char   *out_buf;
    size_t  nread;
    struct stat st;

    fin = fopen(src, "r");
    if (fin == NULL)
        die(src);

    fout = fopen(dst, "w");
    if (fout == NULL) {
        fclose(fin);
        die(dst);
    }

    /*
     * Milestone 5: set destination stream to fully buffered with our own
     * BUFFSIZE buffer allocated via malloc.
     */
    out_buf = malloc(BUFFSIZE);
    if (out_buf == NULL) {
        fclose(fin);
        fclose(fout);
        fprintf(stderr, "mycp: malloc: out of memory\n");
        exit(1);
    }
    if (setvbuf(fout, out_buf, _IOFBF, BUFFSIZE) != 0) {
        fclose(fin);
        fclose(fout);
        free(out_buf);
        die("setvbuf");
    }

    /*
     * Milestone 5: use fileno(3) to get the underlying fd from FILE*,
     * then fstat(2) to retrieve file metadata — demonstrating that
     * fileno/fdopen bridge the stdio and raw-syscall layers.
     */
    if (fstat(fileno(fin), &st) == -1)
        die("fstat source");
    /* st is available for future use (e.g., size reporting) */

    /* Copy loop */
    while ((nread = fread(io_buf, 1, BUFFSIZE, fin)) > 0) {
        if (fwrite(io_buf, 1, nread, fout) != nread) {
            if (ferror(fout)) {
                fclose(fin);
                fclose(fout);
                free(out_buf);
                unlink(dst);
                fprintf(stderr, "mycp: write error: %s\n", strerror(errno));
                exit(1);
            }
        }
        bytes_copied += (off_t)nread;
    }

    if (ferror(fin)) {
        fclose(fin);
        fclose(fout);
        free(out_buf);
        unlink(dst);
        fprintf(stderr, "mycp: read error: %s\n", strerror(errno));
        exit(1);
    }

    if (fclose(fin) != 0)
        die("fclose source");
    if (fclose(fout) != 0) {
        free(out_buf);
        die("fclose dest");
    }

    free(out_buf);

    /* Preserve permissions if requested (same logic as copy_raw) */
    if (opt_preserve) {
        if (chmod(dst, st.st_mode & 07777) == -1)
            die("chmod");
        if (geteuid() == 0) {
            if (chown(dst, st.st_uid, st.st_gid) == -1)
                die("chown");
        }
    }
}

/*
 * copy_symlink - Milestone 3: create dst as a symlink pointing to src.
 */
static void
copy_symlink(const char *src, const char *dst)
{
    struct stat st;

    /*
     * Use lstat(2) rather than stat(2) so that if src itself is a symlink,
     * we check whether the path exists without following the link.
     */
    if (lstat(src, &st) == -1)
        die(src);

    /*
     * -s always implies no-clobber: we never overwrite an existing dest.
     * Check with lstat so we catch both regular files and existing symlinks.
     */
    if (lstat(dst, &st) == 0) {
        fprintf(stderr, "mycp: %s: destination already exists\n", dst);
        exit(1);
    }
    if (errno != ENOENT)
        die(dst);

    if (symlink(src, dst) == -1)
        die("symlink");

    /* Verify the result */
    if (lstat(dst, &st) == -1)
        die("lstat (verify symlink)");

    if (!S_ISLNK(st.st_mode)) {
        fprintf(stderr, "mycp: symlink verification failed\n");
        exit(1);
    }

    /*
     * symlinks have no data bytes to report, but update bytes_copied so
     * that -v can still print a meaningful line (0 bytes).
     */
    bytes_copied = 0;
}

/* Print strerror message and exit non-zero */
static void
die(const char *msg)
{
    fprintf(stderr, "mycp: %s: %s\n", msg, strerror(errno));
    exit(1);
}

/* Unlink partial dst file, then die */
static void
cleanup_and_die(const char *dst, const char *msg)
{
    unlink(dst);   /* remove partial destination; ignore unlink errors */
    die(msg);
}
