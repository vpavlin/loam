LOCAL_PATH := $(call my-dir)

# liblogosdelivery v0.41.0 (prebuilt; needs librln.so from zerokit v2.0.2 beside it).
include $(CLEAR_VARS)

LOCAL_MODULE := logosdelivery
LOCAL_SRC_FILES := ../$(TARGET_ARCH_ABI)/liblogosdelivery.so

include $(PREBUILT_SHARED_LIBRARY)

# libloamrln: RLN proofs on the phone (native/loamrln, Rust; logos-rln-module's stateless zerokit 3.0 engine).
include $(CLEAR_VARS)

LOCAL_MODULE := loamrln
LOCAL_SRC_FILES := ../$(TARGET_ARCH_ABI)/libloamrln.so

include $(PREBUILT_SHARED_LIBRARY)

# TinyCBOR: the generated request/reply codecs (generated/logosdelivery.h, static
# inline) encode/decode with it, so it is linked statically into the JNI shim.
include $(CLEAR_VARS)

LOCAL_MODULE := tinycbor
LOCAL_SRC_FILES := $(addprefix tinycbor/, \
	cborencoder.c cborencoder_close_container_checked.c \
	cborparser.c cborparser_dup_string.c cborerrorstrings.c)
LOCAL_CFLAGS := -std=gnu99 -O2

include $(BUILD_STATIC_LIBRARY)

# The JNI shim. Include root = this dir: liblogosdelivery.h pulls in
# generated/logosdelivery.h, whose prelude includes <tinycbor/cbor.h>.
include $(CLEAR_VARS)

LOCAL_SRC_FILES := logos_messaging_ffi.c loam_rln.c
LOCAL_MODULE := logos_messaging_jni
LOCAL_C_INCLUDES := $(LOCAL_PATH)
LOCAL_CFLAGS := -std=gnu99 -Wno-unused-function
LOCAL_LDLIBS := -llog
# Android 15+ devices with 16 KB pages
LOCAL_LDFLAGS := -Wl,-z,max-page-size=16384
LOCAL_SHARED_LIBRARIES := logosdelivery loamrln
LOCAL_STATIC_LIBRARIES := tinycbor

include $(BUILD_SHARED_LIBRARY)
