# Application.mk for Moonlight

ifeq (rayneo,$(PRODUCT_FLAVOR))
    # RayNeo X3 Pro runs Android 12 (minSdk 30); static C++ STL avoids
    # conflicting with any C++ runtime inside the vendor SDK AAR.
    APP_PLATFORM := android-30
    APP_STL := c++_static
else
    # Our minimum version is Android 5.0
    APP_PLATFORM := android-21
endif

# We support 16KB pages
APP_SUPPORT_FLEXIBLE_PAGE_SIZES := true
