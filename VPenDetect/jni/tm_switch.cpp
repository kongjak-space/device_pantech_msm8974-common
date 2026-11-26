#include <cerrno>
#include <fcntl.h>
#include <jni.h>
#include <sys/ioctl.h>
#include <unistd.h>

extern "C" JNIEXPORT jint JNICALL
Java_org_lineageos_settings_device_VPenDetect_setTouchMode(JNIEnv*, jclass, jint mode) {
    // The vendor ABI takes the mode value, not a pointer to it.
    if (mode != 0 && mode != 2 && mode != 3) {
        return -EINVAL;
    }
    int fd;
    do {
        fd = open("/dev/touch_fops", O_RDWR | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return -errno;
    }
    int result;
    do {
        result = ioctl(fd, 6001, static_cast<unsigned long>(mode));
    } while (result < 0 && errno == EINTR);
    const int error = result < 0 ? errno : 0;
    if (close(fd) < 0 && error == 0) {
        return -errno;
    }
    return -error;
}
