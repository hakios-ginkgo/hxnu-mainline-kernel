/*
 * RPM over GLINK in message RAM (bsd/dev/board/soc/rpm_glink.c): bus clocks and power rails on
 * SM6125/trinket-class SoCs without RPMh.
 */
#ifndef _DARWIN_RPM_GLINK_H
#define _DARWIN_RPM_GLINK_H

#include <stdbool.h>
#include <stdint.h>

/* Open UEFI's GLINK "rpm_requests" channel and ask for BIMC/SNOC/CE1 clocks. */
bool darwin_rpm_glink_init(void);

/* Vote MX (mx=true) or CX (mx=false) rail level (clamped to NOM=256 floor). */
bool darwin_rpm_glink_rail_level(const char *what, bool mx, uint32_t level);

#endif /* _DARWIN_RPM_GLINK_H */
