/*
 * Copyright (C) 2014 The Android Open Source Project
 * Copyright (C) 2016 The Mokee Project
 * Copyright (C) 2016 The CyanogenMod Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define LOG_TAG "FingerprintHal_msm8974"
#define LOG_NDEBUG 1

#include <dlfcn.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <log/log.h>
#include <openssl/mem.h>
#include <openssl/sha.h>

#include "fpc1080.h"

/******************************************************************************/

static void notify_msg(fpc_fingerprint_device_t* vdev, const fingerprint_msg_t* msg) {
    fingerprint_notify_t notify;

    pthread_mutex_lock(&vdev->lock);
    notify = vdev->device.notify;
    pthread_mutex_unlock(&vdev->lock);

    if (notify != NULL)
        notify(msg);
}

static uint32_t get_active_gid(fpc_fingerprint_device_t* vdev) {
    uint32_t gid;

    pthread_mutex_lock(&vdev->lock);
    gid = vdev->active_gid;
    pthread_mutex_unlock(&vdev->lock);

    return gid;
}

static void send_error_notice(fpc_fingerprint_device_t* vdev, fingerprint_error_t error_info) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_ERROR;
    msg.data.error = error_info;
    ALOGI("error_info=%d", (int)error_info);

    notify_msg(vdev, &msg);
}

static void send_acquired_notice(fpc_fingerprint_device_t* vdev,
        fingerprint_acquired_info_t acquired_info) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_ACQUIRED;
    msg.data.acquired.acquired_info = acquired_info;
    ALOGI("acqu_info=%d", (int)acquired_info);

    notify_msg(vdev, &msg);
}

static void send_enroll_notice(fpc_fingerprint_device_t* vdev, uint32_t fid, uint32_t remaining) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_TEMPLATE_ENROLLING;
    msg.data.enroll.finger.gid = get_active_gid(vdev);
    msg.data.enroll.finger.fid = fid;
    msg.data.enroll.samples_remaining = remaining;

    notify_msg(vdev, &msg);
}

/* Class 1: the fixed ABI token stays empty; this matcher has no HAT signing key. */
static void send_authenticated_notice(fpc_fingerprint_device_t* vdev, uint32_t fid) {
    fingerprint_msg_t msg = {0};

    send_acquired_notice(vdev, FINGERPRINT_ACQUIRED_GOOD);
    msg.type = FINGERPRINT_AUTHENTICATED;
    msg.data.authenticated.finger.gid = get_active_gid(vdev);
    msg.data.authenticated.finger.fid = fid;
    notify_msg(vdev, &msg);
}

static void send_remove_notice(fpc_fingerprint_device_t* vdev, uint32_t fid, uint32_t remaining) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_TEMPLATE_REMOVED;
    msg.data.removed.finger.gid = get_active_gid(vdev);
    msg.data.removed.finger.fid = fid;
    msg.data.removed.remaining_templates = remaining;

    notify_msg(vdev, &msg);
}

static void send_enumerate_notice(fpc_fingerprint_device_t* vdev, uint32_t fid,
        uint32_t remaining) {
    fingerprint_msg_t msg = {0};
    msg.type = FINGERPRINT_TEMPLATE_ENUMERATING;
    msg.data.enumerated.finger.gid = get_active_gid(vdev);
    msg.data.enumerated.finger.fid = fid;
    msg.data.enumerated.remaining_templates = remaining;

    notify_msg(vdev, &msg);
}

/******************************************************************************/

static uint64_t now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t get_64bit_rand(void) {
    uint64_t r = 0;

    arc4random_buf(&r, sizeof(r));
    return r != 0 ? r : 1;
}

static void get_template_path(fpc_fingerprint_device_t* vdev, char* path, size_t size) {
    pthread_mutex_lock(&vdev->lock);
    strlcpy(path, vdev->template_path, size);
    pthread_mutex_unlock(&vdev->lock);
}

/* Returns the number of enrolled fingers. Call with engine_lock held. */
static int list_fingers_locked(fpc_fingerprint_device_t* vdev, const char* path, int* list) {
    int count, kept = 0;
    int raw[FPC1080_MAX_FINGERS + 1];
    uint32_t used = 0;

    if (path[0] == '\0')
        return -EINVAL;
    if (access(path, F_OK) != 0)
        return errno == ENOENT ? 0 : -errno;

    count = vdev->engine.get_enrolled_finger_list(path, raw, FPC1080_MAX_FINGERS + 1);
    if (count < 0 || count > FPC1080_MAX_FINGERS + 1) {
        ALOGE("CS_GetEnrolledFingerList failed: %d", count);
        return -EIO;
    }

    for (int i = 0; i < count; i++) {
        /* Finger zero is reserved by Android, including for legacy templates. */
        if (raw[i] == 0)
            continue;
        if (raw[i] < 1 || raw[i] > FPC1080_MAX_FINGERS ||
                (used & (1u << raw[i])) || kept == FPC1080_MAX_FINGERS)
            return -EIO;
        used |= 1u << raw[i];
        list[kept++] = raw[i];
    }

    return kept;
}

static int remove_template_files(const char* path) {
    char backup[PATH_MAX];
    int ret = 0;

    if (unlink(path) != 0 && errno != ENOENT)
        ret = -errno;
    if (snprintf(backup, sizeof(backup), "%s.bak", path) >= (int)sizeof(backup))
        return -ENAMETOOLONG;
    if (unlink(backup) != 0 && errno != ENOENT)
        ret = -errno;
    return ret;
}

static int read_authenticator_id(fpc_fingerprint_device_t* vdev, const char* path,
        uint64_t* value) {
    int list[FPC1080_MAX_FINGERS];
    uint8_t buffer[4096], digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX context;
    int count, fd, ret = 0;

    *value = 0;
    pthread_mutex_lock(&vdev->engine_lock);
    count = list_fingers_locked(vdev, path, list);
    pthread_mutex_unlock(&vdev->engine_lock);
    if (count <= 0)
        return count;

    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -errno;
    SHA256_Init(&context);
    for (;;) {
        ssize_t size = read(fd, buffer, sizeof(buffer));
        if (size < 0) {
            if (errno == EINTR)
                continue;
            ret = -errno;
            break;
        }
        if (size == 0)
            break;
        SHA256_Update(&context, buffer, (size_t)size);
    }
    if (close(fd) != 0 && ret == 0)
        ret = -errno;
    if (ret == 0) {
        SHA256_Final(digest, &context);
        memcpy(value, digest, sizeof(*value));
        if (*value == 0)
            *value = 1;
    }
    OPENSSL_cleanse(buffer, sizeof(buffer));
    OPENSSL_cleanse(digest, sizeof(digest));
    OPENSSL_cleanse(&context, sizeof(context));
    return ret;
}

static int update_authenticator_id(fpc_fingerprint_device_t* vdev) {
    char path[PATH_MAX];
    uint64_t value;
    int ret;

    get_template_path(vdev, path, sizeof(path));
    ret = read_authenticator_id(vdev, path, &value);
    pthread_mutex_lock(&vdev->lock);
    vdev->authenticator_id = value;
    pthread_mutex_unlock(&vdev->lock);
    return ret;
}

static bool operation_active(fpc_fingerprint_device_t* vdev, uint32_t generation) {
    bool active;

    pthread_mutex_lock(&vdev->lock);
    active = vdev->generation == generation;
    pthread_mutex_unlock(&vdev->lock);

    return active;
}

static void finish_operation(fpc_fingerprint_device_t* vdev, uint32_t generation) {
    pthread_mutex_lock(&vdev->lock);
    if (vdev->generation == generation)
        vdev->state = STATE_IDLE;
    pthread_mutex_unlock(&vdev->lock);
}

/* A missing or unreadable optional case is unavailable, not an empty capture. */
static bool sensor_present(void) {
#ifdef FPC1080_SENSOR_OPTIONAL
    char value;
    ssize_t count;
    int fd = open(FPC1080_PRESENT_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    do {
        count = read(fd, &value, 1);
    } while (count < 0 && errno == EINTR);
    close(fd);
    return count == 1 && value == '1';
#else
    return true;
#endif
}

/*
 * Captures one swipe into vdev->frames and returns the number of frames.
 * Frames are read while the capture runs because the driver buffer is smaller
 * than a slow swipe. deadline_ms is ignored when 0.
 */
static int capture_swipe(fpc_fingerprint_device_t* vdev, uint32_t generation,
        uint64_t deadline_ms) {
    const size_t capacity = FPC1080_MAX_FRAMES * FPC1080_FRAME_SIZE;
    size_t offset = 0;
    int result = 0;
    int fd;

    if (!sensor_present())
        return -ENODEV;
    fd = open(FPC1080_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    if (ioctl(fd, FPC1080_IOCTL_START_CAPTURE, 0) != 0) {
        result = -errno;
        close(fd);
        return result;
    }

    for (;;) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int ready;

        if (!operation_active(vdev, generation)) {
            result = -ECANCELED;
            break;
        }
        if (!sensor_present()) {
            result = -ENODEV;
            break;
        }
        if (deadline_ms != 0 && now_ms() >= deadline_ms) {
            result = -ETIMEDOUT;
            break;
        }
        ready = poll(&pfd, 1, FPC1080_POLL_INTERVAL_MS);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            result = -errno;
            break;
        }
        if (ready == 0)
            continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) {
            result = -EIO;
            break;
        }
        if (pfd.revents & POLLIN) {
            ssize_t count;
            if (offset == capacity) {
                result = -EOVERFLOW;
                break;
            }
            count = read(fd, vdev->frames + offset, capacity - offset);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                result = count < 0 ? -errno : -EIO;
                break;
            }
            offset += (size_t)count;
        } else if (pfd.revents & POLLHUP) {
            break;
        } else {
            result = -EIO;
            break;
        }
    }

    if (result < 0)
        ioctl(fd, FPC1080_IOCTL_ABORT_CAPTURE, 0);
    if (close(fd) != 0 && result >= 0)
        result = -errno;
    if (result >= 0 && !sensor_present())
        result = -ENODEV;
    if (result >= 0 && (offset == 0 || offset % FPC1080_FRAME_SIZE != 0))
        result = -EIO;
    if (result < 0) {
        OPENSSL_cleanse(vdev->frames, offset);
        return result;
    }
    return (int)(offset / FPC1080_FRAME_SIZE);
}

static int get_staging_path(const char* path, char* staging) {
    int length = snprintf(staging, PATH_MAX, "%s.enroll", path);
    if (length < 0)
        return -EINVAL;
    return length >= PATH_MAX ? -ENAMETOOLONG : 0;
}

static int prepare_staging_template(const char* path, const char* staging) {
    uint8_t buffer[4096];
    int input, output, ret;

    ret = remove_template_files(staging);
    if (ret != 0)
        return ret;
    input = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (input < 0)
        return errno == ENOENT ? 0 : -errno;
    output = open(staging, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (output < 0) {
        ret = -errno;
        close(input);
        return ret;
    }
    for (;;) {
        ssize_t size = read(input, buffer, sizeof(buffer));
        size_t offset = 0;
        if (size < 0) {
            if (errno == EINTR)
                continue;
            ret = -errno;
            break;
        }
        if (size == 0)
            break;
        while (offset < (size_t)size) {
            ssize_t written = write(output, buffer + offset, (size_t)size - offset);
            if (written < 0 && errno == EINTR)
                continue;
            if (written <= 0) {
                ret = written < 0 ? -errno : -EIO;
                break;
            }
            offset += (size_t)written;
        }
        if (ret != 0)
            break;
    }
    if (close(input) != 0 && ret == 0)
        ret = -errno;
    if (close(output) != 0 && ret == 0)
        ret = -errno;
    OPENSSL_cleanse(buffer, sizeof(buffer));
    return ret;
}

/* Call with lock held; only complete staged template sets become visible. */
static int commit_staging_template_locked(fpc_fingerprint_device_t* vdev, const char* path,
        const char* staging) {
    char backup[PATH_MAX];
    uint64_t value;
    int fd, ret = read_authenticator_id(vdev, staging, &value);

    if (ret != 0)
        return ret;
    if (value == 0) {
        ret = remove_template_files(path);
        if (ret == 0)
            vdev->authenticator_id = 0;
        return ret;
    }
    fd = open(staging, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return -errno;
    if (fchmod(fd, 0600) != 0 || fsync(fd) != 0)
        ret = -errno;
    if (close(fd) != 0 && ret == 0)
        ret = -errno;
    if (ret != 0)
        return ret;
    if (snprintf(backup, sizeof(backup), "%s.bak", path) >= (int)sizeof(backup))
        return -ENAMETOOLONG;
    if (unlink(backup) != 0 && errno != ENOENT)
        return -errno;
    if (rename(staging, path) != 0)
        return -errno;
    vdev->authenticator_id = value;
    return 0;
}

static void do_enroll(fpc_fingerprint_device_t* vdev, uint32_t generation) {
    char path[PATH_MAX], staging[PATH_MAX];
    uint32_t fid, timeout_sec;
    uint64_t deadline_ms;
    int trial = 0;
    bool completed = false;
    fingerprint_error_t error = FINGERPRINT_ERROR_UNABLE_TO_PROCESS;

    get_template_path(vdev, path, sizeof(path));
    pthread_mutex_lock(&vdev->lock);
    fid = vdev->enroll_fid;
    timeout_sec = vdev->enroll_timeout_sec;
    pthread_mutex_unlock(&vdev->lock);
    deadline_ms = now_ms() + (uint64_t)timeout_sec * 1000;
    if (get_staging_path(path, staging) != 0) {
        if (operation_active(vdev, generation)) {
            finish_operation(vdev, generation);
            send_error_notice(vdev, error);
        }
        return;
    }
    if (prepare_staging_template(path, staging) != 0)
        goto done;

    while (trial < FPC1080_ENROLL_SAMPLES) {
        int frames = capture_swipe(vdev, generation, deadline_ms);
        int ret;

        if (frames < 0) {
            error = frames == -ETIMEDOUT ? FINGERPRINT_ERROR_TIMEOUT
                                       : FINGERPRINT_ERROR_HW_UNAVAILABLE;
            break;
        }
        if (!operation_active(vdev, generation)) {
            OPENSSL_cleanse(vdev->frames, (size_t)frames * FPC1080_FRAME_SIZE);
            break;
        }
        pthread_mutex_lock(&vdev->engine_lock);
        ret = vdev->engine.enrol(vdev->frames, frames, (int)fid, trial, staging);
        if (ret == 0 && vdev->engine.is_enrolled((int)fid, staging) <= 0)
            ret = -EIO;
        pthread_mutex_unlock(&vdev->engine_lock);
        OPENSSL_cleanse(vdev->frames, (size_t)frames * FPC1080_FRAME_SIZE);
        if (!operation_active(vdev, generation))
            break;
        if (!sensor_present()) {
            error = FINGERPRINT_ERROR_HW_UNAVAILABLE;
            break;
        }
        if (now_ms() >= deadline_ms) {
            error = FINGERPRINT_ERROR_TIMEOUT;
            break;
        }
        if (ret == CS_ERROR_IMAGE_TOO_SHORT) {
            send_acquired_notice(vdev, FINGERPRINT_ACQUIRED_PARTIAL);
            continue;
        }
        if (ret != 0)
            break;
        trial++;
        if (trial == FPC1080_ENROLL_SAMPLES) {
            pthread_mutex_lock(&vdev->lock);
            if (vdev->generation != generation)
                ret = -ECANCELED;
            else if (!sensor_present())
                ret = -ENODEV;
            else
                ret = commit_staging_template_locked(vdev, path, staging);
            if (ret == 0) {
                vdev->state = STATE_IDLE;
                completed = true;
            }
            pthread_mutex_unlock(&vdev->lock);
            if (ret != 0) {
                if (ret == -ENODEV)
                    error = FINGERPRINT_ERROR_HW_UNAVAILABLE;
                break;
            }
        }
        send_acquired_notice(vdev, FINGERPRINT_ACQUIRED_GOOD);
        send_enroll_notice(vdev, fid, FPC1080_ENROLL_SAMPLES - trial);
    }

done:
    if (remove_template_files(staging) != 0)
        ALOGE("cannot remove staged enrollment");
    if (!completed && operation_active(vdev, generation)) {
        finish_operation(vdev, generation);
        send_error_notice(vdev, error);
    }
}

static void do_scan(fpc_fingerprint_device_t* vdev, uint32_t generation) {
    char path[PATH_MAX];
    int list[FPC1080_MAX_FINGERS], count;

    get_template_path(vdev, path, sizeof(path));
    pthread_mutex_lock(&vdev->engine_lock);
    count = list_fingers_locked(vdev, path, list);
    pthread_mutex_unlock(&vdev->engine_lock);
    if (count <= 0) {
        if (operation_active(vdev, generation)) {
            finish_operation(vdev, generation);
            send_error_notice(vdev, FINGERPRINT_ERROR_UNABLE_TO_PROCESS);
        }
        return;
    }
    while (operation_active(vdev, generation)) {
        int frames = capture_swipe(vdev, generation, 0);
        int ret;
        bool enrolled = false;

        if (!operation_active(vdev, generation)) {
            if (frames > 0)
                OPENSSL_cleanse(vdev->frames, (size_t)frames * FPC1080_FRAME_SIZE);
            return;
        }
        if (frames < 0) {
            finish_operation(vdev, generation);
            send_error_notice(vdev, FINGERPRINT_ERROR_HW_UNAVAILABLE);
            return;
        }
        pthread_mutex_lock(&vdev->engine_lock);
        vdev->engine.set_security_level(FPC1080_SECURITY_LEVEL);
        ret = vdev->engine.verify(vdev->frames, frames, path);
        pthread_mutex_unlock(&vdev->engine_lock);
        OPENSSL_cleanse(vdev->frames, (size_t)frames * FPC1080_FRAME_SIZE);
        if (!operation_active(vdev, generation))
            return;
        if (!sensor_present()) {
            finish_operation(vdev, generation);
            send_error_notice(vdev, FINGERPRINT_ERROR_HW_UNAVAILABLE);
            return;
        }
        for (int i = 0; i < count; i++)
            enrolled |= list[i] == ret;
        if (ret > 0 && enrolled) {
            finish_operation(vdev, generation);
            send_authenticated_notice(vdev, (uint32_t)ret);
            return;
        }
        if (ret == CS_ERROR_IMAGE_TOO_SHORT) {
            send_acquired_notice(vdev, FINGERPRINT_ACQUIRED_PARTIAL);
            continue;
        }
        if (ret == CS_ERROR_NO_MATCH || ret == 0) {
            send_authenticated_notice(vdev, 0);
            continue;
        }
        ALOGE("CS_Verify failed: %d", ret);
        finish_operation(vdev, generation);
        send_error_notice(vdev, FINGERPRINT_ERROR_UNABLE_TO_PROCESS);
        return;
    }
}


static void* worker_thread(void* data) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)data;

    pthread_mutex_lock(&vdev->lock);
    for (;;) {
        worker_state_t state;
        uint32_t generation;

        while (vdev->state == STATE_IDLE)
            pthread_cond_wait(&vdev->cond, &vdev->lock);
        state = vdev->state;
        generation = vdev->generation;
        if (state == STATE_EXIT)
            break;
        vdev->worker_busy = true;
        pthread_mutex_unlock(&vdev->lock);
        if (state == STATE_ENROLL)
            do_enroll(vdev, generation);
        else if (state == STATE_SCAN)
            do_scan(vdev, generation);
        pthread_mutex_lock(&vdev->lock);
        vdev->worker_busy = false;
        pthread_cond_broadcast(&vdev->cond);
    }
    pthread_mutex_unlock(&vdev->lock);
    return NULL;
}

/* Call with vdev->lock held. */
static void request_state_locked(fpc_fingerprint_device_t* vdev, worker_state_t state) {
    vdev->state = state;
    vdev->generation++;
    pthread_cond_broadcast(&vdev->cond);
}


/* Hold api_lock until the worker and its callbacks have drained. */
static bool stop_operation(fpc_fingerprint_device_t* vdev) {
    bool active;

    pthread_mutex_lock(&vdev->lock);
    active = vdev->state != STATE_IDLE;
    if (active)
        request_state_locked(vdev, STATE_IDLE);
    while (vdev->worker_busy)
        pthread_cond_wait(&vdev->cond, &vdev->lock);
    pthread_mutex_unlock(&vdev->lock);
    return active;
}

static int check_request(fpc_fingerprint_device_t* vdev, uint32_t gid) {
    int ret = 0;

    pthread_mutex_lock(&vdev->lock);
    while (vdev->state == STATE_IDLE && vdev->worker_busy)
        pthread_cond_wait(&vdev->cond, &vdev->lock);
    if (vdev->state != STATE_IDLE || vdev->worker_busy)
        ret = -EBUSY;
    else if (vdev->template_path[0] == '\0' || vdev->active_gid != gid ||
            vdev->device.notify == NULL)
        ret = -EINVAL;
    pthread_mutex_unlock(&vdev->lock);
    return ret;
}
/******************************************************************************/

static uint64_t fingerprint_get_auth_id(struct fingerprint_device* device) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    uint64_t authenticator_id;

    pthread_mutex_lock(&vdev->lock);
    authenticator_id = vdev->authenticator_id;
    pthread_mutex_unlock(&vdev->lock);

    return authenticator_id;
}

static int fingerprint_set_active_group(struct fingerprint_device* device, uint32_t gid,
        const char* path) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    char template_path[PATH_MAX], staging[PATH_MAX];
    struct stat st;
    int ret;

    if (path == NULL || path[0] != '/')
        return -EINVAL;
    if (stat(path, &st) != 0)
        return -errno;
    if (!S_ISDIR(st.st_mode))
        return -ENOTDIR;
    if (snprintf(template_path, sizeof(template_path), "%s/%s", path, FPC1080_TEMPLATE_NAME) >=
            (int)sizeof(template_path))
        return -ENAMETOOLONG;
    ret = get_staging_path(template_path, staging);
    if (ret != 0)
        return ret;

    pthread_mutex_lock(&vdev->api_lock);
    pthread_mutex_lock(&vdev->lock);
    if (vdev->active_gid == gid && strcmp(vdev->template_path, template_path) == 0) {
        pthread_mutex_unlock(&vdev->lock);
        pthread_mutex_unlock(&vdev->api_lock);
        return 0;
    }
    pthread_mutex_unlock(&vdev->lock);
    if (stop_operation(vdev))
        send_error_notice(vdev, FINGERPRINT_ERROR_CANCELED);
    ret = remove_template_files(staging);
    if (ret != 0) {
        pthread_mutex_unlock(&vdev->api_lock);
        return ret;
    }
    pthread_mutex_lock(&vdev->lock);
    vdev->active_gid = gid;
    vdev->challenge = 0;
    vdev->authenticator_id = 0;
    strlcpy(vdev->template_path, template_path, sizeof(vdev->template_path));
    pthread_mutex_unlock(&vdev->lock);
    ret = update_authenticator_id(vdev);
    if (ret != 0) {
        pthread_mutex_lock(&vdev->lock);
        vdev->template_path[0] = '\0';
        pthread_mutex_unlock(&vdev->lock);
    }
    pthread_mutex_unlock(&vdev->api_lock);
    return ret;
}

static int fingerprint_authenticate(struct fingerprint_device* device, uint64_t operation_id,
        uint32_t gid) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    int ret;

    if (operation_id != 0)
        return -EINVAL;
    pthread_mutex_lock(&vdev->api_lock);
    ret = check_request(vdev, gid);
    if (ret == 0) {
        pthread_mutex_lock(&vdev->lock);
        request_state_locked(vdev, STATE_SCAN);
        pthread_mutex_unlock(&vdev->lock);
    }
    pthread_mutex_unlock(&vdev->api_lock);
    return ret;
}

static int fingerprint_enroll(struct fingerprint_device* device, const hw_auth_token_t* hat,
        uint32_t gid, uint32_t timeout_sec) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    char path[PATH_MAX];
    int list[FPC1080_MAX_FINGERS];
    uint32_t used = 0, fid;
    int count, ret;

    if (hat == NULL || hat->version != HW_AUTH_TOKEN_VERSION)
        return -EINVAL;
    if (timeout_sec == 0)
        return -EINVAL;

    pthread_mutex_lock(&vdev->api_lock);
    ret = check_request(vdev, gid);
    if (ret != 0)
        goto out;
    /* Class 1 relies on framework credential confirmation, not HMAC verification. */
    pthread_mutex_lock(&vdev->lock);
    if (vdev->challenge == 0 || hat->challenge != vdev->challenge ||
            !(be32toh(hat->authenticator_type) & HW_AUTH_PASSWORD) || hat->user_id == 0)
        ret = -EPERM;
    pthread_mutex_unlock(&vdev->lock);
    if (ret != 0)
        goto out;

    get_template_path(vdev, path, sizeof(path));
    pthread_mutex_lock(&vdev->engine_lock);
    count = list_fingers_locked(vdev, path, list);
    pthread_mutex_unlock(&vdev->engine_lock);
    if (count < 0) {
        ret = count;
        goto out;
    }
    for (int i = 0; i < count; i++)
        used |= 1u << list[i];
    for (fid = 1; fid <= FPC1080_MAX_FINGERS; fid++) {
        if (!(used & (1u << fid)))
            break;
    }
    if (fid > FPC1080_MAX_FINGERS) {
        send_error_notice(vdev, FINGERPRINT_ERROR_NO_SPACE);
        goto out;
    }

    pthread_mutex_lock(&vdev->lock);
    vdev->enroll_fid = fid;
    vdev->enroll_timeout_sec = timeout_sec;
    request_state_locked(vdev, STATE_ENROLL);
    pthread_mutex_unlock(&vdev->lock);
out:
    pthread_mutex_unlock(&vdev->api_lock);
    return ret;
}

static uint64_t fingerprint_pre_enroll(struct fingerprint_device* device) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    uint64_t challenge = 0;

    pthread_mutex_lock(&vdev->api_lock);
    pthread_mutex_lock(&vdev->lock);
    while (vdev->state == STATE_IDLE && vdev->worker_busy)
        pthread_cond_wait(&vdev->cond, &vdev->lock);
    if (vdev->state == STATE_IDLE && !vdev->worker_busy) {
        challenge = get_64bit_rand();
        vdev->challenge = challenge;
    }
    pthread_mutex_unlock(&vdev->lock);
    pthread_mutex_unlock(&vdev->api_lock);
    return challenge;
}

static int fingerprint_post_enroll(struct fingerprint_device* device) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;

    pthread_mutex_lock(&vdev->api_lock);
    if (stop_operation(vdev))
        send_error_notice(vdev, FINGERPRINT_ERROR_CANCELED);
    pthread_mutex_lock(&vdev->lock);
    vdev->challenge = 0;
    pthread_mutex_unlock(&vdev->lock);
    pthread_mutex_unlock(&vdev->api_lock);
    return 0;
}

static int fingerprint_cancel(struct fingerprint_device* device) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;

    pthread_mutex_lock(&vdev->api_lock);
    stop_operation(vdev);
    send_error_notice(vdev, FINGERPRINT_ERROR_CANCELED);
    pthread_mutex_unlock(&vdev->api_lock);
    return 0;
}

static int fingerprint_enumerate(struct fingerprint_device* device) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    char path[PATH_MAX];
    int list[FPC1080_MAX_FINGERS];
    int count, ret;

    pthread_mutex_lock(&vdev->api_lock);
    ret = check_request(vdev, get_active_gid(vdev));
    if (ret != 0)
        goto out;
    get_template_path(vdev, path, sizeof(path));
    pthread_mutex_lock(&vdev->engine_lock);
    count = list_fingers_locked(vdev, path, list);
    pthread_mutex_unlock(&vdev->engine_lock);
    if (count < 0) {
        ret = count;
        goto out;
    }
    if (count == 0)
        send_enumerate_notice(vdev, 0, 0);
    for (int i = 0; i < count; i++)
        send_enumerate_notice(vdev, (uint32_t)list[i], (uint32_t)(count - i - 1));
out:
    pthread_mutex_unlock(&vdev->api_lock);
    return ret;
}

static int fingerprint_remove(struct fingerprint_device* device, uint32_t gid, uint32_t fid) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;
    char path[PATH_MAX], staging[PATH_MAX];
    int list[FPC1080_MAX_FINGERS], remaining[FPC1080_MAX_FINGERS];
    int count, left, ret;
    bool found = false;

    if (fid > FPC1080_MAX_FINGERS)
        return -EINVAL;
    pthread_mutex_lock(&vdev->api_lock);
    ret = check_request(vdev, gid);
    if (ret != 0)
        goto out;
    get_template_path(vdev, path, sizeof(path));
    ret = get_staging_path(path, staging);
    if (ret != 0)
        goto out;
    pthread_mutex_lock(&vdev->engine_lock);
    count = list_fingers_locked(vdev, path, list);
    pthread_mutex_unlock(&vdev->engine_lock);
    if (count < 0) {
        ret = count;
        goto out;
    }
    for (int i = 0; i < count; i++)
        found |= (uint32_t)list[i] == fid;
    if (fid == 0) {
        ret = remove_template_files(path);
    } else if (found) {
        ret = prepare_staging_template(path, staging);
        if (ret == 0) {
            pthread_mutex_lock(&vdev->engine_lock);
            ret = vdev->engine.delete_template((int)fid, staging);
            if (ret == 0) {
                left = list_fingers_locked(vdev, staging, remaining);
                if (left != count - 1)
                    ret = -EIO;
                for (int i = 0; i < left; i++) {
                    if ((uint32_t)remaining[i] == fid)
                        ret = -EIO;
                }
            }
            pthread_mutex_unlock(&vdev->engine_lock);
        }
        if (ret == 0) {
            pthread_mutex_lock(&vdev->lock);
            ret = commit_staging_template_locked(vdev, path, staging);
            pthread_mutex_unlock(&vdev->lock);
        }
    }
    if (remove_template_files(staging) != 0 && ret == 0)
        ret = -EIO;
    if (fid == 0 || (found && ret != 0)) {
        int id_ret = update_authenticator_id(vdev);
        if (ret == 0)
            ret = id_ret;
    }
    if (ret != 0) {
        send_error_notice(vdev, FINGERPRINT_ERROR_UNABLE_TO_REMOVE);
        ret = 0;
        goto out;
    }
    if (fid != 0)
        send_remove_notice(vdev, fid, 0);
    else if (count == 0)
        send_remove_notice(vdev, 0, 0);
    else {
        for (int i = 0; i < count; i++)
            send_remove_notice(vdev, (uint32_t)list[i], (uint32_t)(count - i - 1));
    }
out:
    pthread_mutex_unlock(&vdev->api_lock);
    return ret;
}

static int set_notify_callback(struct fingerprint_device* device, fingerprint_notify_t notify) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;

    if (notify == NULL)
        return -EINVAL;
    pthread_mutex_lock(&vdev->api_lock);
    if (stop_operation(vdev))
        send_error_notice(vdev, FINGERPRINT_ERROR_CANCELED);
    pthread_mutex_lock(&vdev->lock);
    device->notify = notify;
    pthread_mutex_unlock(&vdev->lock);
    pthread_mutex_unlock(&vdev->api_lock);
    return 0;
}

/******************************************************************************/

static int load_engine(fpc_engine_t* engine) {
    engine->handle = dlopen(FPC1080_ENGINE_LIB, RTLD_NOW | RTLD_LOCAL);
    if (engine->handle == NULL) {
        ALOGE("cannot load %s: %s", FPC1080_ENGINE_LIB, dlerror());
        return -ENODEV;
    }

    engine->enrol = (cs_enrol_t)dlsym(engine->handle, "CS_Enrol");
    engine->verify = (cs_verify_t)dlsym(engine->handle, "CS_Verify");
    engine->set_security_level =
            (cs_set_security_level_t)dlsym(engine->handle, "CS_SetSecurityLevel");
    engine->is_enrolled = (cs_is_enrolled_t)dlsym(engine->handle, "CS_IsEnrolled");
    engine->get_enrolled_finger_list =
            (cs_get_enrolled_finger_list_t)dlsym(engine->handle, "CS_GetEnrolledFingerList");
    engine->delete_template = (cs_delete_template_t)dlsym(engine->handle, "CS_DeleteTemplate");

    if (!engine->enrol || !engine->verify || !engine->set_security_level ||
            !engine->is_enrolled || !engine->get_enrolled_finger_list ||
            !engine->delete_template) {
        ALOGE("missing symbols in %s", FPC1080_ENGINE_LIB);
        dlclose(engine->handle);
        engine->handle = NULL;
        return -ENODEV;
    }

    return 0;
}

static void free_device(fpc_fingerprint_device_t* vdev) {
    if (vdev->engine.handle != NULL)
        dlclose(vdev->engine.handle);
    pthread_cond_destroy(&vdev->cond);
    pthread_mutex_destroy(&vdev->engine_lock);
    pthread_mutex_destroy(&vdev->api_lock);
    pthread_mutex_destroy(&vdev->lock);
    free(vdev->frames);
    free(vdev);
}

static int fingerprint_close(hw_device_t* device) {
    fpc_fingerprint_device_t* vdev = (fpc_fingerprint_device_t*)device;

    if (vdev == NULL)
        return -EINVAL;
    pthread_mutex_lock(&vdev->api_lock);

    pthread_mutex_lock(&vdev->lock);
    vdev->challenge = 0;
    request_state_locked(vdev, STATE_EXIT);
    pthread_mutex_unlock(&vdev->lock);

    pthread_join(vdev->worker, NULL);
    pthread_mutex_unlock(&vdev->api_lock);
    free_device(vdev);

    return 0;
}

static int fingerprint_open(const hw_module_t* module, const char __unused* id,
        hw_device_t** device) {
    fpc_fingerprint_device_t* vdev;
    int ret;

    if (device == NULL)
        return -EINVAL;
    *device = NULL;

    vdev = (fpc_fingerprint_device_t*)calloc(1, sizeof(fpc_fingerprint_device_t));
    if (vdev == NULL)
        return -ENOMEM;

    ret = pthread_mutex_init(&vdev->lock, NULL);
    if (ret != 0)
        goto fail_device;
    ret = pthread_mutex_init(&vdev->api_lock, NULL);
    if (ret != 0)
        goto fail_lock;
    ret = pthread_mutex_init(&vdev->engine_lock, NULL);
    if (ret != 0)
        goto fail_api_lock;
    ret = pthread_cond_init(&vdev->cond, NULL);
    if (ret != 0)
        goto fail_engine_lock;

    vdev->frames = (uint8_t*)malloc(FPC1080_MAX_FRAMES * FPC1080_FRAME_SIZE);
    if (vdev->frames == NULL) {
        free_device(vdev);
        return -ENOMEM;
    }

    ret = load_engine(&vdev->engine);
    if (ret != 0) {
        free_device(vdev);
        return ret;
    }

    vdev->device.common.tag = HARDWARE_DEVICE_TAG;
    vdev->device.common.version = HARDWARE_MODULE_API_VERSION(2, 1);
    vdev->device.common.module = (struct hw_module_t*)module;
    vdev->device.common.close = fingerprint_close;

    vdev->device.pre_enroll = fingerprint_pre_enroll;
    vdev->device.enroll = fingerprint_enroll;
    vdev->device.post_enroll = fingerprint_post_enroll;
    vdev->device.get_authenticator_id = fingerprint_get_auth_id;
    vdev->device.set_active_group = fingerprint_set_active_group;
    vdev->device.authenticate = fingerprint_authenticate;
    vdev->device.cancel = fingerprint_cancel;
    vdev->device.enumerate = fingerprint_enumerate;
    vdev->device.remove = fingerprint_remove;
    vdev->device.set_notify = set_notify_callback;
    vdev->device.notify = NULL;

    vdev->state = STATE_IDLE;

    ret = pthread_create(&vdev->worker, NULL, worker_thread, vdev);
    if (ret != 0) {
        free_device(vdev);
        return -ret;
    }

    *device = &vdev->device.common;

    return 0;

fail_engine_lock:
    pthread_mutex_destroy(&vdev->engine_lock);
fail_api_lock:
    pthread_mutex_destroy(&vdev->api_lock);
fail_lock:
    pthread_mutex_destroy(&vdev->lock);
fail_device:
    free(vdev);
    return -ret;
}

static struct hw_module_methods_t fingerprint_module_methods = {
    .open = fingerprint_open,
};

fingerprint_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag                = HARDWARE_MODULE_TAG,
        .module_api_version = FINGERPRINT_MODULE_API_VERSION_2_1,
        .hal_api_version    = HARDWARE_HAL_API_VERSION,
        .id                 = FINGERPRINT_HARDWARE_MODULE_ID,
        .name               = "Pantech FPC1080 Fingerprint HAL",
        .author             = "ljzyal(ljzyal@gmail.com)",
        .methods            = &fingerprint_module_methods,
    },
};
