/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __QRTR_H_
#define __QRTR_H_

#include <linux/types.h>

struct sk_buff;

/* endpoint node id auto assignment */
#define QRTR_EP_NID_AUTO (-1)

/**
 * struct qrtr_endpoint - endpoint handle
 * @xmit: Callback for outgoing packets
 * @wakeup: Optional callback for an incoming packet queued to a userspace
 *	    socket, called in the context of qrtr_endpoint_post()
 *
 * The socket buffer passed to the xmit function becomes owned by the endpoint
 * driver.  As such, when the driver is done with the buffer, it should
 * call kfree_skb() on failure, or consume_skb() on success.
 *
 * A transport that can wake the system reports a wakeup event from @wakeup:
 * userspace may have to handle the packet, e.g. an incoming call. Packets for
 * kernel sockets (the name service, QMI clients in drivers) are handled
 * without userspace and don't call @wakeup, so the replies a driver gets
 * while it suspends don't abort a system suspend.
 */
struct qrtr_endpoint {
	int (*xmit)(struct qrtr_endpoint *ep, struct sk_buff *skb);
	void (*wakeup)(struct qrtr_endpoint *ep);
	/* private: not for endpoint use */
	struct qrtr_node *node;
};

int qrtr_endpoint_register(struct qrtr_endpoint *ep, unsigned int nid);

void qrtr_endpoint_unregister(struct qrtr_endpoint *ep);

void qrtr_endpoint_hello(struct qrtr_endpoint *ep);

void qrtr_node_flush_hello(unsigned int nid);

int qrtr_endpoint_post(struct qrtr_endpoint *ep, const void *data, size_t len);

int qrtr_ns_init(void);

void qrtr_ns_remove(void);

#endif
