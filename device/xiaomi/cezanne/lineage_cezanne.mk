# Shipping API 29 would add the legacy HIDL CAS and OMX services
# (base_vendor.mk, read at inherit time: set before the inherits); both are
# deprecated at our FCM level 202604, media runs on Codec2
TARGET_REQUIRES_HIDL_CAS_HAL := false
TARGET_SUPPORTS_OMX_SERVICE := false

# arm64 only: netbpfload refuses 32-bit userspace on 6.13+ kernels
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

$(call inherit-product, device/xiaomi/cezanne/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

PRODUCT_NAME := lineage_cezanne
PRODUCT_DEVICE := cezanne
PRODUCT_BRAND := Redmi
PRODUCT_MODEL := Redmi K30 Ultra
PRODUCT_MANUFACTURER := Xiaomi
PRODUCT_SYSTEM_NAME := cezanne
PRODUCT_SYSTEM_DEVICE := cezanne
