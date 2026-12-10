package vendor.cezanne.ai;

/**
 * A YUV 4:2:0 picture in shared memory, I420: height rows of width bytes of
 * Y, then U and V, each height / 2 rows of width / 2 bytes, no padding.
 * Even width and height.
 */
@VintfStability
parcelable Yuv420 {
    ParcelFileDescriptor memory;
    int width;
    int height;
}
