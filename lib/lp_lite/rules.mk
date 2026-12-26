LOCAL_DIR := $(GET_LOCAL_DIR)

OBJS += \
	$(LOCAL_DIR)/lp_lite.o \
	$(LOCAL_DIR)/lp_sha256.o

INCLUDES += -I$(LOCAL_DIR)
