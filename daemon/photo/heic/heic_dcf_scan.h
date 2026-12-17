/* Let the stock DCF name scanner keep our HEIC photos across restarts. */
#ifndef MAGIC_HEIC_DCF_SCAN_H
#define MAGIC_HEIC_DCF_SCAN_H
#include <stdint.h>

/* 1 when "left" is the ".HEIC" extension and "right" is the ".JPG" literal. */
int ml_heic_dcf_alias(const char *left, const char *right);

/* 1 when a return address lies inside one of the scanner's classifiers. */
int ml_heic_dcf_classifier(uintptr_t caller, uintptr_t base);

#endif
