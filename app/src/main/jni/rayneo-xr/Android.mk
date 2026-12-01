LOCAL_PATH := $(call my-dir)

# Only build the RayNeo X3 Pro OpenXR renderer for the rayneo product flavor.
# OpenXR symbols are resolved dynamically from RayNeo's vendor libopenxr_loader.so
# after Java binds FFalconXRClient and calls System.loadLibrary("openxr_loader").
ifeq (rayneo,$(PRODUCT_FLAVOR))
include $(CLEAR_VARS)

LOCAL_MODULE := rayneo-xr-renderer
LOCAL_SRC_FILES := rayneo_xr_jni.cpp
LOCAL_C_INCLUDES := $(LOCAL_PATH)/third_party/openxr/include
LOCAL_CPPFLAGS := -std=c++17 -Wall -Wextra -Werror -Wno-missing-field-initializers -fno-exceptions -fno-rtti
LOCAL_LDLIBS := -lEGL -lGLESv3 -landroid -llog -ldl -lm

include $(BUILD_SHARED_LIBRARY)
endif
