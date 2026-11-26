/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <hidl/Status.h>
#include <unistd.h>

#include <cerrno>
#include <string_view>

namespace vendor::lineage::livedisplay::V2_0::pantech {

// Pantech uses textual commands rather than the generic sysfs HAL's integers.
template <typename Interface>
class PanelMode final : public Interface {
  public:
    PanelMode(const char* path, std::string_view enabled, bool acl = false)
        : path_(path), enabled_(enabled), acl_(acl) {}

    ::android::hardware::Return<bool> isEnabled() override {
        ::android::base::unique_fd fd(open(path_, O_RDONLY | O_CLOEXEC));
        char buffer[16];
        ssize_t count = fd < 0 ? -1 : TEMP_FAILURE_RETRY(read(fd, buffer, sizeof(buffer)));
        if (count < 0) {
            PLOG(ERROR) << "Cannot read " << path_;
            return false;
        }

        std::string_view value(buffer, count);
        const auto end = value.find_last_not_of(" \t\r\n");
        value = end == std::string_view::npos ? std::string_view{} : value.substr(0, end + 1);
        if (value == "off") return false;
        if (value == enabled_ || (acl_ && (value == "25" || value == "30" || value == "50"))) {
            return true;
        }

        LOG(ERROR) << "Invalid panel state from " << path_ << ": " << value;
        return false;
    }

    ::android::hardware::Return<bool> setEnabled(bool enabled) override {
        const std::string_view command = enabled ? enabled_ : std::string_view("off");
        ::android::base::unique_fd fd(open(path_, O_WRONLY | O_CLOEXEC | O_TRUNC));
        if (fd < 0 || TEMP_FAILURE_RETRY(write(fd, command.data(), command.size())) !=
                              static_cast<ssize_t>(command.size())) {
            PLOG(ERROR) << "Cannot update " << path_;
            return false;
        }
        return true;
    }

  private:
    const char* const path_;
    const std::string_view enabled_;
    const bool acl_;
};

}  // namespace vendor::lineage::livedisplay::V2_0::pantech
