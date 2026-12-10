package vendor.cezanne.ai;

/**
 * A picture in shared memory (a memfd or ashmem region): height rows of
 * width * 3 bytes, RGB, no padding.
 */
@VintfStability
parcelable Picture {
    ParcelFileDescriptor memory;
    int width;
    int height;
}
