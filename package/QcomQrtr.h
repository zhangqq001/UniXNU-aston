/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The IPC router (QRTR, v1 transmit and optional compact receive) on one link to one remote node. Say hello, announce
 * our services to the remote once it has said hello, answer flow control, and keep the list of the services the remote announces. Our
 * services are ports with a receive callback. No allocation and no waiting: the owner feeds every received packet in and gives a send
 * callback that queues one packet (it may refuse; the counters show it). */
#ifndef QCOM_QRTR_H
#define QCOM_QRTR_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_QRTR_HEADER 32u
#define QCOM_QRTR_PORT_CTRL 0xfffffffeu
#define QCOM_QRTR_NODE_BROADCAST 0xffffffffu
#define QCOM_QRTR_MAX_LOCAL 4u
#define QCOM_QRTR_MAX_REMOTE 32u

enum {
    QCOM_QRTR_DATA = 1, QCOM_QRTR_HELLO = 2, QCOM_QRTR_BYE = 3, QCOM_QRTR_NEW_SERVER = 4, QCOM_QRTR_DEL_SERVER = 5,
    QCOM_QRTR_DEL_CLIENT = 6, QCOM_QRTR_RESUME_TX = 7, QCOM_QRTR_EXIT = 8, QCOM_QRTR_PING = 9, QCOM_QRTR_NEW_LOOKUP = 10,
    QCOM_QRTR_DEL_LOOKUP = 11,
};

typedef struct QcomQrtr QcomQrtr;
typedef struct {uint32_t service, instance, node, port;} QcomQrtrServer;
/* One packet of length bytes (header included); returns 0 when queued. */
typedef int (*QcomQrtrSend)(void *context, const uint8_t *packet, uint32_t length);
/* A data packet for one of our ports from node:port. */
typedef void (*QcomQrtrReceive)(void *context, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from_port, const uint8_t *data,
                                uint32_t length);

struct QcomQrtr {
    uint32_t local_node, remote_node;  /* remote_node: QCOM_QRTR_NODE_BROADCAST until the remote's hello */
    uint8_t hello_sent, hello_received;
    uint8_t addressed_resumes; /* IPCRTR sends RESUME_TX to the originating data endpoint. */
    QcomQrtrSend send;
    void *send_context;
    struct {uint32_t service, instance, port; uint8_t client; QcomQrtrReceive receive; void *context;} local[QCOM_QRTR_MAX_LOCAL];
    uint32_t local_count;
    QcomQrtrServer remote[QCOM_QRTR_MAX_REMOTE];
    QcomQrtrServer *directory; /* optional caller storage, for MPSS links with more services than ADSP */
    uint32_t remote_count, remote_limit, remote_dropped;
    /* counters for the log */
    uint32_t rx_packets, rx_data, rx_bad, rx_unrouted, tx_packets, tx_refused, resumes_sent;
};

void qcom_qrtr_init(QcomQrtr *q, uint32_t local_node, QcomQrtrSend send, void *send_context);
/* Set once after init, before the first hello. The caller owns the storage for the lifetime of this link. */
int qcom_qrtr_directory(QcomQrtr *q, QcomQrtrServer *storage, uint32_t count);
const QcomQrtrServer *qcom_qrtr_server(const QcomQrtr *q, uint32_t index);
/* Bind a reply port without advertising it as a service. */
int qcom_qrtr_add_client(QcomQrtr *q, uint32_t port, QcomQrtrReceive receive, void *context);
/* Adds one of our services (instance as announced: version | instance << 8) on port; announced to the remote after its hello, or at
 * once when that has been. Returns 0, or -1 when full. */
int qcom_qrtr_add_service(QcomQrtr *q, uint32_t service, uint32_t instance, uint32_t port, QcomQrtrReceive receive, void *context);
/* The link is up: says hello. */
void qcom_qrtr_start(QcomQrtr *q);
/* A view into one complete packet. Decode once before any board-specific
 * source, destination and service checks. Keep the packet until dispatch returns. */
typedef struct {
    uint32_t type, src_node, src_port, dst_node, dst_port, confirm, size, body;
    const uint8_t *data;
} QcomQrtrFrame;
int qcom_qrtr_decode(const uint8_t *packet, uint32_t length, int compact, QcomQrtrFrame *frame);
int qcom_qrtr_dispatch(QcomQrtr *q, const QcomQrtrFrame *frame);
/* One received packet. Returns 0, or -1 when it was not a valid packet. */
int qcom_qrtr_receive(QcomQrtr *q, const uint8_t *packet, uint32_t length);
/* A data packet from our port to the remote's node:port. capacity bounds the packet built on the stack. Returns 0 when queued. */
int qcom_qrtr_send_data(QcomQrtr *q, uint32_t from_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length);
/* Index of a remote service in the list, -1 when not announced. */
int qcom_qrtr_find_remote(const QcomQrtr *q, uint32_t service);

/* ---- QMI messages carried in data packets: a 7-byte header (type, transaction, message id, length) and TLVs ---- */
#define QCOM_QMI_HEADER 7u
enum {QCOM_QMI_REQUEST = 0, QCOM_QMI_RESPONSE = 2, QCOM_QMI_INDICATION = 4};
typedef struct {uint8_t type; uint16_t transaction, message; const uint8_t *tlvs; uint32_t length;} QcomQmiMessage;
int qcom_qmi_parse(const uint8_t *data, uint32_t length, QcomQmiMessage *m);
/* The value of TLV type in m (length in *size), or null. */
const uint8_t *qcom_qmi_tlv(const QcomQmiMessage *m, uint8_t type, uint32_t *size);

/* ---- the service locator (service 64): which protection domains provide a service ---- */
#define QCOM_SERVLOC_SERVICE 0x40u
#define QCOM_SERVLOC_INSTANCE 0x101u  /* as announced: version 0x101, instance 0 */
#define QCOM_SERVLOC_GET_DOMAIN_LIST 0x21u
typedef struct {const char *domain; uint32_t instance; const char *const *services;} QcomPdDomain;
/* Answers a locator request (a whole QMI message) into out; returns the answer's length, 0 when the request is not one to answer. Every
 * domain provides "tms/servreg"; services lists the others. */
uint32_t qcom_servloc_answer(const QcomPdDomain *domains, unsigned count, const uint8_t *request, uint32_t length, uint8_t *out,
                             uint32_t capacity);

#ifdef __cplusplus
}
#endif
#endif
