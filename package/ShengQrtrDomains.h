/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SHENG_QRTR_DOMAINS_H
#define SHENG_QRTR_DOMAINS_H
#include <stddef.h>
#include "QcomQrtr.h"

/* Service records from adspua, adspr, battmgr, adsps, cdspr and modemr
 * on PJE110. qcom_servloc_answer includes tms/servreg for each entry. */
static inline uint32_t sheng_domain_list(const uint8_t *data, uint32_t length, uint8_t *out, uint32_t capacity)
{
    static const char *const audio[] = {"avs/audio", NULL};
    static const char *const gps[] = {"gps/gps_service", NULL};
    static const QcomPdDomain domains[] = {
        {"msm/adsp/audio_pd", 74, audio}, {"msm/adsp/root_pd", 74, NULL}, {"msm/adsp/charger_pd", 74, NULL},
        {"msm/adsp/sensor_pd", 74, NULL}, {"msm/cdsp/root_pd", 76, NULL}, {"msm/modem/root_pd", 180, gps},
    };
    return qcom_servloc_answer(domains, sizeof domains / sizeof domains[0], data, length, out, capacity);
}
#endif
