LOCAL_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_MODULE := libtm_switch
LOCAL_SRC_FILES := tm_switch.cpp
LOCAL_HEADER_LIBRARIES := jni_headers
LOCAL_CFLAGS := -Wall -Wextra -Werror
LOCAL_MODULE_TAGS := optional

include $(BUILD_SHARED_LIBRARY)
