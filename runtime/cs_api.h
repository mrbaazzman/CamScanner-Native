#ifndef CAMSCANNER_CS_API_H
#define CAMSCANNER_CS_API_H

#ifdef __cplusplus
extern "C" {
#endif

/* Load the multi-image guest binary (build/guest_multi.bin) and initialize
 * the CamScanner shadow model. Returns 0 on success.
 * guest_bin_path: path to guest_multi.bin produced by build/make_guest_bins.py.
 * Extra arena bytes beyond the file image are reserved for model activations. */
int cs_init(const char *guest_bin_path);

/* Deshadow one BGR image (w*h*3 bytes, contiguous) in place via the
 * recompiled libmagicenhancer Java entry point. Returns its JNI-style
 * return code (0 = success). Not thread-safe: one caller at a time. */
int cs_deshadow_bgr(const unsigned char *bgr, int w, int h, unsigned char *out_bgr);

void cs_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
