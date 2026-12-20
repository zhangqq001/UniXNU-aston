/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PJE110 MPSS IPCRTR link. Single caller, no allocation. Each instance belongs to
 * one link and must stay at the same address until that link is torn down. */
#ifndef ASTON_X70_CONTROL_H
#define ASTON_X70_CONTROL_H
#include "QcomQrtr.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    AstonX70AppsNode = 1, AstonX70ModemNode = 0, AstonX70Servers = 128,
    AstonX70Wds = 1, AstonX70Dms = 2, AstonX70Nas = 3, AstonX70Wms = 5,
    AstonX70Voice = 9, AstonX70Uim = 11, AstonX70Wda = 26,
    AstonX70CardStatus = 0, AstonX70Registration, AstonX70PacketStatus, AstonX70BasicCount,
    AstonX70OperatingMode = AstonX70BasicCount, AstonX70SignalInfo, AstonX70DataFormat, AstonX70QueryCount
};
enum {
    AstonX70Online = 0, AstonX70Offline = 3, AstonX70PersistentLowPower = 6, AstonX70ModeUnknown = 255,
    AstonX70LteRsrp = 1, AstonX70NrRsrp = 2, AstonX70InfoUnavailable = 74
};
enum {
    AstonX70Ok = 0, AstonX70Waiting = 1, AstonX70NoEndpoint = -1, AstonX70Busy = -2,
    AstonX70Transport = -3, AstonX70Invalid = -4, AstonX70Rejected = -5, AstonX70Timeout = -6,
    AstonX70Changed = -7
};

typedef struct {
    uint32_t link, ul_protocol, dl_protocol, dl_packets, dl_bytes, ul_packets, ul_bytes, dl_min_pad;
    uint8_t qos;
} AstonX70Format;

typedef struct {
    uint8_t valid; /* bit per completed query. Zero is a valid state for some fields. */
    uint8_t card_count, card_state[2]; /* 0 absent, 1 present, 2 error */
    uint8_t registration, packet_attach;
    uint8_t packet_status; /* WDS client view, independent of Android's default data subscription */
    uint8_t mode, signal_valid; /* mode 0 is online only with a successful DMS response */
    int16_t lte_rsrp, nr_rsrp; /* dBm when the matching signal_valid bit is set */
    AstonX70Format format;
} AstonX70Status;

typedef struct {
    QcomQrtr router;
    QcomQrtrServer servers[AstonX70Servers];
    QcomQrtrServer source[AstonX70QueryCount];
    AstonX70Status status;
    uint32_t client_port;
    uint16_t transaction;
    uint16_t protocol_error; /* last request, meaningful only for AstonX70Rejected */
    uint8_t pending, query;
    uint64_t started_ms;
    int result;
} AstonX70Control;

/* The basic sample has three GETs. DMS Get Operating Mode, NAS Get Signal
 * Info and WDA Get Data Format are separate, explicit diagnostics. No SETs. */
void aston_x70_clear_basic(AstonX70Control *link);
uint32_t aston_x70_service(unsigned query);
int aston_x70_request(unsigned query, uint16_t transaction, uint8_t out[QCOM_QMI_HEADER]);
int aston_x70_reply(unsigned query, uint16_t transaction, const uint8_t *data, uint32_t length, AstonX70Status *status);
int aston_x70_open(AstonX70Control *link, QcomQrtrSend send, void *context, uint32_t port);
void aston_x70_close(AstonX70Control *link);
const QcomQrtrServer *aston_x70_endpoint(const AstonX70Control *link, uint32_t service);
int aston_x70_feed(AstonX70Control *link, const uint8_t *packet, uint32_t length);
int aston_x70_query(AstonX70Control *link, unsigned query, uint64_t now_ms);
int aston_x70_poll(AstonX70Control *link, uint64_t now_ms);

#ifdef __cplusplus
}
#endif
#endif
