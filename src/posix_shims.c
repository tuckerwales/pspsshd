#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

ssize_t pread(int fd, void* buf, size_t nbytes, off_t offset)
{
    off_t current;
    ssize_t rc;

    current = lseek(fd, 0, SEEK_CUR);
    if (current < 0) {
        return -1;
    }

    if (lseek(fd, offset, SEEK_SET) < 0) {
        return -1;
    }

    rc = read(fd, buf, nbytes);
    if (lseek(fd, current, SEEK_SET) < 0 && rc >= 0) {
        return -1;
    }

    return rc;
}

ssize_t pwrite(int fd, const void* buf, size_t nbytes, off_t offset)
{
    off_t current;
    ssize_t rc;

    current = lseek(fd, 0, SEEK_CUR);
    if (current < 0) {
        return -1;
    }

    if (lseek(fd, offset, SEEK_SET) < 0) {
        return -1;
    }

    rc = write(fd, buf, nbytes);
    if (lseek(fd, current, SEEK_SET) < 0 && rc >= 0) {
        return -1;
    }

    return rc;
}

int utimes(const char* path, const struct timeval times[2])
{
    (void)path;
    (void)times;
    return 0;
}
