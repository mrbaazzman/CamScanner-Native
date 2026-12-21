#ifndef CAMSCANNER_CV_SHIM_H
#define CAMSCANNER_CV_SHIM_H

#include <stdint.h>
#include "cpu_aarch64.h"

/* OpenCV 3.4.2 (custom opencv-mobile build in the APK) guest-layout shim.
 * Returns 1 if sym is a cv:: symbol handled here; aborts on cv symbols not
 * yet implemented (Phase 4b); returns 0 for non-cv symbols. */
int cv_shim_handle(Cpu *c, const char *sym);

#endif
