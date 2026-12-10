# Mesa for Android (Mali-G77)

`build-mesa.sh` builds Mesa 26.2.5 with the G77 patches of cezanne-linux-port
(`software-patches/mesa`, the same set the Arch port runs) for Android on
the build PC, with the NDK (r28c, API 35, `-Dandroid-stub=true`):

- `libEGL_mesa`, `libGLESv1_CM_mesa`, `libGLESv2_mesa` + `libgallium_dri`
  (panfrost), `vulkan.panfrost` (PanVK v9 with the job manager patches).
- libdrm and expat linked in statically (the vendor partition has its own).
- AOSP's external/mesa3d only generates the gfxstream drivers; IMapper5
  support needs AOSP's libui headers, so buffer metadata comes from minigbm's
  gralloc0 module through Mesa's "cros" gralloc backend.
- The OpenCL C kernels of panfrost / PanVK are compiled by host tools from a
  native build of the same patched source (`buildpc/host-tools.sh`).

`buildpc/` holds the scripts as they run there; `Android.bp` turns the
output into vendor prebuilts (scripts/sync-tree.sh copies both into
`device/xiaomi/cezanne-mesa` of the checkout).
