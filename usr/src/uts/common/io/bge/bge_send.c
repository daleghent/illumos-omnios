/*
 * CDDL HEADER START
 *
 * The contents of this file are subject to the terms of the
 * Common Development and Distribution License (the "License").
 * You may not use this file except in compliance with the License.
 *
 * You can obtain a copy of the license at usr/src/OPENSOLARIS.LICENSE
 * or http://www.opensolaris.org/os/licensing.
 * See the License for the specific language governing permissions
 * and limitations under the License.
 *
 * When distributing Covered Code, include this CDDL HEADER in each
 * file and include the License file at usr/src/OPENSOLARIS.LICENSE.
 * If applicable, add the following below this CDDL HEADER, with the
 * fields enclosed by brackets "[]" replaced with your own identifying
 * information: Portions Copyright [yyyy] [name of copyright owner]
 *
 * CDDL HEADER END
 */

/*
 * Copyright (c) 2010-2013, by Broadcom, Inc.
 * All Rights Reserved.
 */

/*
 * Copyright (c) 2002, 2010, Oracle and/or its affiliates.
 * All rights reserved.
 * Copyright 2026 RackTop Systems, Inc.
 */

#include "bge_impl.h"


/*
 * The transmit-side code uses an allocation process which is similar
 * to some theme park roller-coaster rides, where riders sit in cars
 * that can go individually, but work better in a train.
 *
 * 1)	RESERVE a place - this doesn't refer to any specific car or
 *	seat, just that you will get a ride.  The attempt to RESERVE a
 *	place can fail if all spaces in all cars are already committed.
 *
 * 2)	Prepare yourself; this may take an arbitrary (but not unbounded)
 *	time, and you can back out at this stage, in which case you must
 *	give up (RENOUNCE) your place.
 *
 * 3)	CLAIM your space - a specific car (the next sequentially
 *	numbered one) is allocated at this stage, and is guaranteed
 *	to be part of the next train to depart.  Once you've done
 *	this, you can't back out, nor wait for any external event
 *	or resource.
 *
 * 4)	Occupy your car - when all CLAIMED cars are OCCUPIED, they
 *	all depart together as a single train!
 *
 * 5)	At the end of the ride, you climb out of the car and RENOUNCE
 *	your right to it, so that it can be recycled for another rider.
 *
 * For each rider, these have to occur in this order, but the riders
 * don't have to stay in the same order at each stage.  In particular,
 * they may overtake each other between RESERVING a place and CLAIMING
 * it, or between CLAIMING and OCCUPYING a space.
 *
 * Once a car is CLAIMED, the train currently being assembled can't go
 * without that car (this guarantees that the cars in a single train
 * make up a consecutively-numbered set).  Therefore, when any train
 * leaves, we know there can't be any riders in transit between CLAIMING
 * and OCCUPYING their cars.  There can be some who have RESERVED but
 * not yet CLAIMED their places.  That's OK, though, because they'll go
 * into the next train.
 */

#define	BGE_DBG		BGE_DBG_SEND	/* debug flag for this code	*/

/*
 * The 5719 can mishandle a send BD whose DMA read is longer than 4 KB,
 * so on that chip a larger packet is spread over several BDs.
 *
 * If bge_tx_dma_max is not 0, send BDs are split at that many bytes (at
 * least BGE_SEND_DMA_MIN) on every chip, so that the split can be tested
 * on other hardware.  It can be set in /etc/system or at run time.
 */
#define	BGE_SEND_DMA_MAX_5719	4096
#define	BGE_SEND_DMA_MIN	256
#define	BGE_SEND_DMA_TAIL	8
uint32_t bge_tx_dma_max = 0;

/*
 * ========== Send-side recycle routines ==========
 */

/*
 * Recycle all the completed buffers in the specified send ring up to
 * (but not including) the consumer index in the status block.
 *
 * This function must advance (srp->tc_next) AND adjust (srp->tx_free)
 * to account for the packets it has recycled.
 *
 * This is a trivial version that just does that and nothing more, but
 * it suffices while there's only one method for sending messages (by
 * copying) and that method doesn't need any special per-buffer action
 * for recycling.
 */
static boolean_t
bge_recycle_ring(bge_t *bgep, send_ring_t *srp)
{
	sw_sbd_t *ssbdp;
	bge_queue_item_t *buf_item;
	bge_queue_item_t *buf_item_head;
	bge_queue_item_t *buf_item_tail;
	bge_queue_t *txbuf_queue;
	uint64_t slot;
	uint64_t n;
	uint64_t nbufs;

	ASSERT(mutex_owned(srp->tc_lock));

	/*
	 * We're about to release one or more places :-)
	 * These ASSERTions check that our invariants still hold:
	 *	there must always be at least one free place
	 *	at this point, there must be at least one place NOT free
	 *	we're not about to free more places than were claimed!
	 */
	ASSERT(srp->tx_free <= srp->desc.nslots);

	buf_item_head = buf_item_tail = NULL;
	for (n = nbufs = 0, slot = srp->tc_next; slot != *srp->cons_index_p;
	    slot = NEXT(slot, srp->desc.nslots)) {
		n++;

		/*
		 * A packet sent with several BDs keeps its buffer on
		 * its last BD; the other BDs have none.
		 */
		ssbdp = &srp->sw_sbds[slot];
		if ((buf_item = ssbdp->pbuf) == NULL)
			continue;
		if (buf_item_head == NULL)
			buf_item_head = buf_item_tail = buf_item;
		else {
			buf_item_tail->next = buf_item;
			buf_item_tail = buf_item;
		}
		ssbdp->pbuf = NULL;
		nbufs++;
	}
	if (n == 0)
		return (B_FALSE);

	/*
	 * Reset the watchdog count: to 0 if all buffers are
	 * now free, or to 1 if some are still outstanding.
	 * Note: non-synchonised access here means we may get
	 * the "wrong" answer, but only in a harmless fashion
	 * (i.e. we deactivate the watchdog because all buffers
	 * are apparently free, even though another thread may
	 * have claimed one before we leave here; in this case
	 * the watchdog will restart on the next send() call).
	 */
	bgep->watchdog = (slot == srp->tx_next) ? 0 : 1;

	/*
	 * Update recycle index and free tx BD number
	 */
	srp->tc_next = slot;
	ASSERT(srp->tx_free + n <= srp->desc.nslots);
	bge_atomic_renounce(&srp->tx_free, n);

	/*
	 * Return tx buffers to buffer push queue
	 */
	txbuf_queue = srp->txbuf_push_queue;
	if (nbufs != 0) {
		mutex_enter(txbuf_queue->lock);
		buf_item_tail->next = txbuf_queue->head;
		txbuf_queue->head = buf_item_head;
		txbuf_queue->count += nbufs;
		mutex_exit(txbuf_queue->lock);
	}

	/*
	 * Check if we need exchange the tx buffer push and pop queue
	 */
	if ((srp->txbuf_pop_queue->count < srp->tx_buffers_low) &&
	    (srp->txbuf_pop_queue->count < txbuf_queue->count)) {
		srp->txbuf_push_queue = srp->txbuf_pop_queue;
		srp->txbuf_pop_queue = txbuf_queue;
	}

	if (srp->tx_flow != 0 || srp->tx_resched_needed)
		ddi_trigger_softintr(bgep->drain_id);

	return (B_TRUE);
}

/*
 * Recycle all returned slots in all rings.
 *
 * To give priority to low-numbered rings, whenever we have recycled any
 * slots in any ring except 0, we restart scanning again from ring 0.
 * Thus, for example, if rings 0, 3, and 10 are carrying traffic, the
 * pattern of recycles might go 0, 3, 10, 3, 0, 10, 0:
 *
 *	0	found some - recycle them
 *	1..2					none found
 *	3	found some - recycle them	and restart scan
 *	0..9					none found
 *	10	found some - recycle them	and restart scan
 *	0..2					none found
 *	3	found some more - recycle them	and restart scan
 *	0	found some more - recycle them
 *	0..9					none found
 *	10	found some more - recycle them	and restart scan
 *	0	found some more - recycle them
 *	1..15					none found
 *
 * The routine returns only when a complete scan has been performed
 * without finding any slots to recycle.
 *
 * Note: the expression (BGE_SEND_RINGS_USED > 1) yields a compile-time
 * constant and allows the compiler to optimise away the outer do-loop
 * if only one send ring is being used.
 */
boolean_t bge_recycle(bge_t *bgep, bge_status_t *bsp);

boolean_t
bge_recycle(bge_t *bgep, bge_status_t *bsp)
{
	send_ring_t *srp;
	uint64_t ring;
	uint64_t tx_rings = bgep->chipid.tx_rings;
	boolean_t tx_done = B_FALSE;

restart:
	ring = 0;
	srp = &bgep->send[ring];
	do {
		/*
		 * For each ring, (srp->cons_index_p) points to the
		 * proper index within the status block (which has
		 * already been sync'd by the caller).
		 */
		ASSERT(srp->cons_index_p == SEND_INDEX_P(bsp, ring));

		if (*srp->cons_index_p == srp->tc_next)
			continue;		/* no slots to recycle	*/
		if (mutex_tryenter(srp->tc_lock) == 0)
			continue;		/* already in process	*/
		tx_done |= bge_recycle_ring(bgep, srp);
		mutex_exit(srp->tc_lock);

		/*
		 * Restart from ring 0, if we're not on ring 0 already.
		 * As H/W selects send BDs totally based on priority and
		 * available BDs on the higher priority ring are always
		 * selected first, driver should keep consistence with H/W
		 * and gives lower-numbered ring with higher priority.
		 */
		if (tx_rings > 1 && ring > 0)
			goto restart;

		/*
		 * Loop over all rings (if there *are* multiple rings)
		 */
	} while (++srp, ++ring < tx_rings);

	return (tx_done);
}


/*
 * ========== Send-side transmit routines ==========
 */
#define	BGE_LSO_MSS_MIN		8	/* the chip's lower limit for <mss> */
#define	TCP_CKSUM_OFFSET	16
#define	UDP_CKSUM_OFFSET	6

static void
bge_pseudo_cksum(uint8_t *buf)
{
	uint32_t cksum;
	uint16_t iphl;
	uint16_t proto;

	/*
	 * Point it to the ip header.
	 */
	buf += sizeof (struct ether_header);

	/*
	 * Calculate the pseudo-header checksum.
	 */
	iphl = 4 * (buf[0] & 0xF);
	cksum = (((uint16_t)buf[2])<<8) + buf[3] - iphl;
	cksum += proto = buf[9];
	cksum += (((uint16_t)buf[12])<<8) + buf[13];
	cksum += (((uint16_t)buf[14])<<8) + buf[15];
	cksum += (((uint16_t)buf[16])<<8) + buf[17];
	cksum += (((uint16_t)buf[18])<<8) + buf[19];
	cksum = (cksum>>16) + (cksum & 0xFFFF);
	cksum = (cksum>>16) + (cksum & 0xFFFF);

	/*
	 * Point it to the TCP/UDP header, and
	 * update the checksum field.
	 */
	buf += iphl + ((proto == IPPROTO_TCP) ?
	    TCP_CKSUM_OFFSET : UDP_CKSUM_OFFSET);

	/*
	 * A real possibility that pointer cast is a problem.
	 * Should be fixed when we know the code better.
	 * E_BAD_PTR_CAST_ALIGN is added to make it temporarily clean.
	 */
	*(uint16_t *)buf = htons((uint16_t)cksum);
}

/*
 * The chip finds the TCP or UDP header of an IPv6 packet only when it
 * directly follows the IPv6 header.  For a packet with extension headers,
 * compute the checksum here, in the frame copied for sending, and return
 * BGE_CKSUM_DONE so that the chip is not asked to.  A frame that the chip
 * can do is BGE_CKSUM_HW.  One that has to be done here and cannot be (the
 * headers do not parse, or do not fit the frame) is BGE_CKSUM_FAIL: sending
 * it would put a frame with no valid checksum on the wire.  As in
 * mac_sw_cksum(), the pseudo-header uses ip6_dst.
 */
typedef enum {
	BGE_CKSUM_HW,		/* the chip can do it: leave it to the chip */
	BGE_CKSUM_DONE,		/* done here: the chip is not to touch it */
	BGE_CKSUM_FAIL		/* cannot be done at all: do not send */
} bge_cksum_t;

static bge_cksum_t
bge_tx_cksum_v6(mblk_t *mp, uint8_t *frame, size_t len)
{
	mac_ether_offload_info_t meoi;
	uint8_t *ip6, *ulp;
	size_t ulp_off, ulp_len, ext_len, cksum_off, i;
	uint32_t sum;

	ip6 = frame + sizeof (struct ether_header);
	if (ip6[6] == IPPROTO_TCP || ip6[6] == IPPROTO_UDP)
		return (BGE_CKSUM_HW);

	mac_ether_offload_info(mp, &meoi);
	if ((meoi.meoi_flags & MEOI_L4INFO_SET) == 0 ||
	    (meoi.meoi_l4proto != IPPROTO_TCP &&
	    meoi.meoi_l4proto != IPPROTO_UDP))
		return (BGE_CKSUM_FAIL);

	/*
	 * <frame> has had any VLAN tag taken out, so it has a plain
	 * Ethernet header whatever meoi_l2hlen says.
	 */
	ulp_off = sizeof (struct ether_header) + meoi.meoi_l3hlen;
	ext_len = meoi.meoi_l3hlen - sizeof (ip6_t);
	ulp_len = (ip6[4] << 8) | ip6[5];
	if (ulp_len < ext_len || ulp_off > len)
		return (BGE_CKSUM_FAIL);
	ulp_len -= ext_len;
	cksum_off = (meoi.meoi_l4proto == IPPROTO_TCP) ?
	    TCP_CKSUM_OFFSET : UDP_CKSUM_OFFSET;
	if (ulp_len > len - ulp_off || ulp_len < cksum_off + 2)
		return (BGE_CKSUM_FAIL);

	ulp = frame + ulp_off;
	ulp[cksum_off] = 0;
	ulp[cksum_off + 1] = 0;

	/* Source and destination addresses, length and next header */
	sum = meoi.meoi_l4proto + (ulp_len >> 16) + (ulp_len & 0xffff);
	for (i = 8; i < sizeof (ip6_t); i += 2)
		sum += (ip6[i] << 8) | ip6[i + 1];

	for (i = 0; i + 1 < ulp_len; i += 2)
		sum += (ulp[i] << 8) | ulp[i + 1];
	if (ulp_len & 1)
		sum += ulp[ulp_len - 1] << 8;

	sum = (sum >> 16) + (sum & 0xffff);
	sum = (sum >> 16) + (sum & 0xffff);
	sum = ~sum & 0xffff;

	/* A UDP checksum of 0 means "none", which IPv6 does not allow */
	if (sum == 0 && meoi.meoi_l4proto == IPPROTO_UDP)
		sum = 0xffff;

	ulp[cksum_off] = sum >> 8;
	ulp[cksum_off + 1] = sum & 0xff;
	return (BGE_CKSUM_DONE);
}

static bge_queue_item_t *
bge_get_txbuf(bge_t *bgep, send_ring_t *srp)
{
	bge_queue_item_t *txbuf_item;
	bge_queue_t *txbuf_queue;

	txbuf_queue = srp->txbuf_pop_queue;
	mutex_enter(txbuf_queue->lock);
	if (txbuf_queue->count == 0) {
		mutex_exit(txbuf_queue->lock);
		txbuf_queue = srp->txbuf_push_queue;
		mutex_enter(txbuf_queue->lock);
		if (txbuf_queue->count == 0) {
			mutex_exit(txbuf_queue->lock);
			/* Try to allocate more tx buffers */
			if (srp->tx_array < srp->tx_array_max) {
				mutex_enter(srp->tx_lock);
				txbuf_item = bge_alloc_txbuf_array(bgep, srp);
				mutex_exit(srp->tx_lock);
			} else
				txbuf_item = NULL;
			return (txbuf_item);
		}
	}
	txbuf_item = txbuf_queue->head;
	txbuf_queue->head = (bge_queue_item_t *)txbuf_item->next;
	txbuf_queue->count--;
	mutex_exit(txbuf_queue->lock);
	txbuf_item->next = NULL;

	return (txbuf_item);
}

/*
 * Send a message by copying it into a preallocated (and premapped) buffer
 */
static void bge_send_copy(bge_t *bgep, sw_txbuf_t *txbuf, mblk_t *mp);

static void
bge_send_copy(bge_t *bgep, sw_txbuf_t *txbuf, mblk_t *mp)
{
	mblk_t *bp;
	uint32_t mblen;
	char *pbuf;

	txbuf->copy_len = 0;
	pbuf = DMA_VPTR(txbuf->buf);
	for (bp = mp; bp != NULL; bp = bp->b_cont) {
		if ((mblen = MBLKL(bp)) == 0)
			continue;
		ASSERT(txbuf->copy_len + mblen <=
		    bgep->chipid.snd_buff_size);
		bcopy(bp->b_rptr, pbuf, mblen);
		pbuf += mblen;
		txbuf->copy_len += mblen;
	}
}

/*
 * Return a chain of tx buffers, linked through <next>, to the push queue
 */
static void
bge_put_txbufs(send_ring_t *srp, bge_queue_item_t *head)
{
	bge_queue_item_t *tail;
	bge_queue_t *txbuf_queue;
	uint32_t n;

	if (head == NULL)
		return;
	for (n = 1, tail = head; tail->next != NULL; tail = tail->next)
		n++;
	txbuf_queue = srp->txbuf_push_queue;
	mutex_enter(txbuf_queue->lock);
	tail->next = txbuf_queue->head;
	txbuf_queue->head = head;
	txbuf_queue->count += n;
	mutex_exit(txbuf_queue->lock);
}

/*
 * Get <n> tx buffers, linked through <next>, or none at all
 */
static bge_queue_item_t *
bge_get_txbufs(bge_t *bgep, send_ring_t *srp, uint32_t n)
{
	bge_queue_item_t *head = NULL;
	bge_queue_item_t *item;

	while (n-- != 0) {
		if ((item = bge_get_txbuf(bgep, srp)) == NULL) {
			bge_put_txbufs(srp, head);
			return (NULL);
		}
		item->next = head;
		head = item;
	}
	return (head);
}

/*
 * Copy an LSO message across a chain of tx buffers, filling each in turn.
 * The headers all land in the first buffer.
 */
static void
bge_send_copy_lso(bge_t *bgep, bge_queue_item_t *item, mblk_t *mp)
{
	sw_txbuf_t *txbuf;
	sw_txbuf_t *prev = NULL;
	mblk_t *bp;
	uint8_t *src;
	char *pbuf;
	uint32_t mblen;
	uint32_t room;
	uint32_t n;

	txbuf = item->item;
	txbuf->copy_len = 0;
	pbuf = DMA_VPTR(txbuf->buf);
	room = bgep->chipid.snd_buff_size;
	for (bp = mp; bp != NULL; bp = bp->b_cont) {
		src = bp->b_rptr;
		for (mblen = MBLKL(bp); mblen != 0; mblen -= n) {
			if (room == 0) {
				prev = txbuf;
				item = item->next;
				ASSERT(item != NULL);
				txbuf = item->item;
				txbuf->copy_len = 0;
				pbuf = DMA_VPTR(txbuf->buf);
				room = bgep->chipid.snd_buff_size;
			}
			n = MIN(mblen, room);
			bcopy(src, pbuf, n);
			src += n;
			pbuf += n;
			room -= n;
			txbuf->copy_len += n;
		}
	}

	/*
	 * A split inside one buffer is handled by bge_send_bd_len().
	 * Also avoid a short DMA read when the message barely crosses
	 * a buffer boundary.  Move eight bytes from the full buffer.
	 */
	if (prev != NULL && txbuf->copy_len <= BGE_SEND_DMA_TAIL) {
		char *last = DMA_VPTR(txbuf->buf);
		char *prior = DMA_VPTR(prev->buf);

		ASSERT(prev->copy_len == bgep->chipid.snd_buff_size);
		prev->copy_len -= BGE_SEND_DMA_TAIL;
		(void) memmove(last + BGE_SEND_DMA_TAIL, last, txbuf->copy_len);
		bcopy(prior + prev->copy_len, last, BGE_SEND_DMA_TAIL);
		txbuf->copy_len += BGE_SEND_DMA_TAIL;
	}
}

/*
 * Set up the headers of a TCP over IPv4 or IPv6 frame for hardware
 * segmentation, and work out its BD <mss> and flags.  The chip takes the
 * TCP checksum of the first segment from the headers, so it is cleared.
 * For IPv4 the chip also takes the IP length, which is set for one
 * segment, and the IP checksum, which is cleared.  The IPv6 payload
 * length is left as the stack set it.  The stack sends no IPv6 extension
 * headers with LSO, so a frame whose next header is not TCP is refused.
 * Returns B_FALSE for a frame the chip cannot segment.
 */
static boolean_t
bge_lso_setup(uint8_t *frame, uint32_t len, uint32_t total, uint32_t mss,
    uint16_t *bd_mss, uint16_t *bd_flags)
{
	uint8_t *ip;
	uint8_t *tcp;
	uint32_t iphlen;
	uint32_t tcphlen;
	uint32_t hlen;
	uint32_t iplen;
	uint16_t type;

	if (mss < BGE_LSO_MSS_MIN || mss > SBD_MSS_MAX ||
	    len < sizeof (struct ether_header) + 20 + 20)
		return (B_FALSE);

	type = ntohs(((struct ether_header *)(void *)frame)->ether_type);
	ip = frame + sizeof (struct ether_header);
	switch (type) {
	case ETHERTYPE_IP:
		iphlen = (ip[0] & 0x0f) << 2;
		if ((ip[0] >> 4) != IPV4_VERSION || iphlen < 20 ||
		    ip[9] != IPPROTO_TCP)
			return (B_FALSE);
		break;
	case ETHERTYPE_IPV6:
		iphlen = sizeof (ip6_t);
		if ((ip[0] >> 4) != 6 || ip[6] != IPPROTO_TCP)
			return (B_FALSE);
		break;
	default:
		return (B_FALSE);
	}
	if (len < sizeof (struct ether_header) + iphlen + 20)
		return (B_FALSE);

	tcp = ip + iphlen;
	tcphlen = (tcp[12] >> 4) << 2;
	if (tcphlen < 20 ||
	    len < sizeof (struct ether_header) + iphlen + tcphlen)
		return (B_FALSE);

	/*
	 * <len> is what is in the first buffer, which has to hold the
	 * headers; <total> is the whole frame.  The chip is only to be given
	 * what is worth segmenting: more TCP payload than one segment.
	 */
	if (total <= sizeof (struct ether_header) + iphlen + tcphlen ||
	    total - (sizeof (struct ether_header) + iphlen + tcphlen) <= mss)
		return (B_FALSE);

	if (type == ETHERTYPE_IP) {
		iplen = iphlen + tcphlen + mss;
		ip[2] = iplen >> 8;
		ip[3] = iplen & 0xff;
		ip[10] = ip[11] = 0;
	}
	tcp[16] = tcp[17] = 0;

	hlen = (iphlen + tcphlen) >> 2;
	*bd_mss = SBD_MSS(mss, hlen);
	*bd_flags = SBD_FLAG_HDRLEN(hlen) | SBD_FLAG_CPU_PRE_DMA |
	    SBD_FLAG_CPU_POST_DMA;
	return (B_TRUE);
}

/*
 * Return the longest DMA read allowed for one send BD, or 0 for no limit
 */
static uint32_t
bge_send_dma_max(bge_t *bgep)
{
	uint32_t dma_max = 0;
	uint32_t force = bge_tx_dma_max;

	if (bgep->chipid.device == DEVICE_ID_5719)
		dma_max = BGE_SEND_DMA_MAX_5719;
	if (force != 0) {
		if (force < BGE_SEND_DMA_MIN)
			force = BGE_SEND_DMA_MIN;
		if (dma_max == 0 || force < dma_max)
			dma_max = force;
	}
	return (dma_max);
}

/*
 * Return the length of the next send BD for a buffer that has <len>
 * bytes left to send, when no BD may be longer than <dma_max> (0 for no
 * limit).  A split never leaves a last piece of BGE_SEND_DMA_TAIL bytes
 * or less, since DMA reads that short are a known problem on some of
 * these chips; a full-size piece is halved instead.
 */
static uint32_t
bge_send_bd_len(uint32_t len, uint32_t dma_max)
{
	if (dma_max == 0 || len <= dma_max)
		return (len);
	if (len - dma_max <= BGE_SEND_DMA_TAIL)
		return (dma_max / 2);
	return (dma_max);
}

/*
 * Fill the Tx buffer descriptors and trigger the h/w transmission
 */
static void
bge_send_serial(bge_t *bgep, send_ring_t *srp)
{
	send_pkt_t *pktp;
	uint64_t txfill_next;
	uint32_t count;
	uint32_t bdcount;
	uint32_t nbds;
	uint32_t tx_next;
	uint32_t first_bd;
	uint32_t nslots;
	uint32_t dma_max;
	uint32_t len;
	uint32_t bdlen;
	uint64_t addr;
	uint16_t flags;
	sw_sbd_t *ssbdp;
	bge_status_t *bsp;
	bge_sbd_t *hw_sbd_p;
	bge_queue_item_t *txbuf_item;
	bge_queue_item_t *next_item;
	sw_txbuf_t *txbuf;
	uint32_t addr_skip;

	/*
	 * Try to hold the tx lock:
	 *	If we are in an interrupt context, use mutex_enter() to
	 *	ensure quick response for tx in interrupt context;
	 *	Otherwise, use mutex_tryenter() to serialize this h/w tx
	 *	BD filling and transmission triggering task.
	 */
	if (servicing_interrupt() != 0)
		mutex_enter(srp->tx_lock);
	else if (mutex_tryenter(srp->tx_lock) == 0)
		return;		/* already in process	*/

	bsp = DMA_VPTR(bgep->status_block);
	txfill_next = srp->txfill_next;
	tx_next = srp->tx_next;
	dma_max = bge_send_dma_max(bgep);
start_tx:
	bdcount = 0;
	first_bd = tx_next;
	for (count = 0; count < bgep->param_drain_max; ++count) {
		pktp = &srp->pktp[txfill_next];
		if (!pktp->tx_ready) {
			if (count == 0)
				srp->tx_block++;
			break;
		}

		/*
		 * Count the BDs this packet needs: one, unless it is
		 * longer than <dma_max>.
		 */
		ASSERT(pktp->txbuf_item != NULL);
		nbds = 0;
		for (txbuf_item = pktp->txbuf_item; txbuf_item != NULL;
		    txbuf_item = txbuf_item->next) {
			txbuf = txbuf_item->item;
			for (len = txbuf->copy_len; len != 0; len -= bdlen) {
				bdlen = bge_send_bd_len(len, dma_max);
				nbds++;
			}
		}

		/*
		 * If there are no enough BDs: try to recycle more
		 */
		if (srp->tx_free <= nbds)
			(void) bge_recycle(bgep, bsp);

		/*
		 * Reserve the BDs
		 */
		if (!bge_atomic_reserve(&srp->tx_free, nbds)) {
			srp->tx_nobd++;
			break;
		}

		/*
		 * Filling the tx BD
		 */

		/*
		 * Go straight to claiming our already-reserved places
		 * on the train!
		 */
		next_item = pktp->txbuf_item;
		pktp->txbuf_item = NULL;
		pktp->tx_ready = B_FALSE;

		/*
		 * Setting hardware send buffer descriptors.  Every BD of
		 * the packet gets the same flags, except that only the
		 * last is marked PACKET_END.  An LSO packet gets the BD
		 * flags and <mss> worked out by bge_lso_setup() instead of
		 * the checksum and jumbo flags.
		 */
		txbuf = next_item->item;
		flags = 0;
		if (pktp->vlan)
			flags |= SBD_FLAG_VLAN_TAG;
		if (pktp->lso_mss != 0) {
			flags |= pktp->lso_flags;
		} else {
			if (pktp->pflags & HCK_IPV4_HDRCKSUM)
				flags |= SBD_FLAG_IP_CKSUM;
			if (pktp->pflags & HCK_FULLCKSUM)
				flags |= SBD_FLAG_TCP_UDP_CKSUM;
			if (!(bgep->chipid.flags & CHIP_FLAG_NO_JUMBO) &&
			    (DEVICE_5717_SERIES_CHIPSETS(bgep) ||
			    DEVICE_5725_SERIES_CHIPSETS(bgep) ||
			    DEVICE_57765_SERIES_CHIPSETS(bgep)) &&
			    (txbuf->copy_len > ETHERMAX + VLAN_TAGSZ))
				flags |= SBD_FLAG_JMB_PKT;
		}

		/*
		 * Each buffer stays with its last BD, so that it is not
		 * recycled until the chip has read it.  The first buffer
		 * starts VLAN_TAGSZ bytes in if its tag was stripped.
		 */
		addr_skip = pktp->vlan ? VLAN_TAGSZ : 0;
		while ((txbuf_item = next_item) != NULL) {
			next_item = txbuf_item->next;
			txbuf_item->next = NULL;
			txbuf = txbuf_item->item;
			ASSERT(txbuf->copy_len != 0);
			/*
			 * The buffer is a slice of a larger DMA area: the
			 * offset is that of the slice within the handle.
			 */
			(void) ddi_dma_sync(txbuf->buf.dma_hdl,
			    txbuf->buf.offset,
			    txbuf->copy_len + addr_skip, DDI_DMA_SYNC_FORDEV);
			addr = txbuf->buf.cookie.dmac_laddress + addr_skip;
			addr_skip = 0;
			for (len = txbuf->copy_len; len != 0; len -= bdlen) {
				bdlen = bge_send_bd_len(len, dma_max);
				ssbdp = &srp->sw_sbds[tx_next];
				ASSERT(ssbdp->pbuf == NULL);
				hw_sbd_p = DMA_VPTR(ssbdp->desc);
				hw_sbd_p->flags = flags;
				hw_sbd_p->host_buf_addr = addr;
				hw_sbd_p->len = bdlen;
				hw_sbd_p->mss = pktp->lso_mss;
				if (pktp->vlan)
					hw_sbd_p->vlan_tci = pktp->vlan_tci;
				addr += bdlen;
				tx_next = NEXT(tx_next, srp->desc.nslots);
				bdcount++;
			}
			ssbdp->pbuf = txbuf_item;
		}
		hw_sbd_p->flags |= SBD_FLAG_PACKET_END;

		txfill_next = NEXT(txfill_next, BGE_SEND_BUF_MAX);
	}

	/*
	 * Trigger h/w to start transmission.
	 */
	if (count != 0) {
		bge_atomic_sub64(&srp->tx_flow, count);
		srp->txfill_next = txfill_next;

		/*
		 * Sync the BDs written, which run from <first_bd> and may
		 * wrap round the end of the ring.  Each BD is a slice of the
		 * ring's DMA area, and the slices are contiguous, so the
		 * first BD's offset starts the range.
		 */
		nslots = srp->desc.nslots;
		ssbdp = &srp->sw_sbds[first_bd];
		if (first_bd + bdcount > nslots) {
			(void) ddi_dma_sync(ssbdp->desc.dma_hdl,
			    ssbdp->desc.offset,
			    (nslots - first_bd) * sizeof (bge_sbd_t),
			    DDI_DMA_SYNC_FORDEV);
			bdcount -= nslots - first_bd;
			ssbdp = &srp->sw_sbds[0];
		}
		(void) ddi_dma_sync(ssbdp->desc.dma_hdl, ssbdp->desc.offset,
		    bdcount * sizeof (bge_sbd_t), DDI_DMA_SYNC_FORDEV);
		bge_mbx_put(bgep, srp->chip_mbx_reg, tx_next);
		srp->tx_next = tx_next;
		atomic_or_32(&bgep->watchdog, 1);

		if (srp->tx_flow != 0 && srp->tx_free > 1)
			goto start_tx;
	}

	mutex_exit(srp->tx_lock);
}

mblk_t *
bge_ring_tx(void *arg, mblk_t *mp)
{
	send_ring_t *srp = arg;
	bge_t *bgep = srp->bgep;
	struct ether_vlan_header *ehp;
	bge_queue_item_t *txbuf_item;
	sw_txbuf_t *txbuf;
	send_pkt_t *pktp;
	uint64_t pkt_slot;
	uint16_t vlan_tci;
	boolean_t tagged;
	uint32_t pflags;
	uint32_t mss;
	uint32_t lsoflags;
	uint32_t nbufs;
	uint16_t bd_mss;
	uint16_t bd_flags;
	char *pbuf;

	ASSERT(mp->b_next == NULL);

	/*
	 * An LSO message is longer than one buffer: it is copied across
	 * as many as it needs.
	 */
	mac_lso_get(mp, &mss, &lsoflags);
	if (!(lsoflags & HW_LSO) || !bgep->lso_enabled)
		lsoflags = 0;
	nbufs = (lsoflags != 0) ?
	    howmany(msgdsize(mp), bgep->chipid.snd_buff_size) : 1;

	/*
	 * Get the s/w tx buffers first
	 */
	txbuf_item = bge_get_txbufs(bgep, srp, nbufs);
	if (txbuf_item == NULL) {
		/* no tx buffer available */
		srp->tx_nobuf++;
		srp->tx_resched_needed = B_TRUE;
		bgep->tx_resched_needed = B_TRUE;
		bge_send_serial(bgep, srp);
		return (mp);
	}

	/*
	 * Copy all mp fragments to the pkt buffer(s)
	 */
	txbuf = txbuf_item->item;
	if (lsoflags != 0)
		bge_send_copy_lso(bgep, txbuf_item, mp);
	else
		bge_send_copy(bgep, txbuf, mp);

	/*
	 * Determine if the packet is VLAN tagged.
	 */
	ASSERT(txbuf->copy_len >= sizeof (struct ether_header));
	pbuf = DMA_VPTR(txbuf->buf);

	ehp = (void *)pbuf;
	if (ehp->ether_tpid == htons(ETHERTYPE_VLAN)) {
		/*
		 * Strip the vlan tag.  Note that a tag is there apart from
		 * its value: a tag of zero is still to be sent.
		 */
		tagged = B_TRUE;
		vlan_tci = ntohs(ehp->ether_tci);
		pbuf = memmove(pbuf + VLAN_TAGSZ, pbuf, 2 * ETHERADDRL);
		txbuf->copy_len -= VLAN_TAGSZ;
	} else {
		tagged = B_FALSE;
		vlan_tci = 0;
	}

	/*
	 * Set up an LSO frame for the chip to segment.  The chip checksums
	 * every segment, so the checksum offload flags do not apply.  A
	 * frame that the chip cannot segment is dropped.
	 */
	bd_mss = bd_flags = 0;
	pflags = 0;
	if (lsoflags != 0) {
		if (!bge_lso_setup((uint8_t *)pbuf, txbuf->copy_len,
		    msgdsize(mp) - (tagged ? VLAN_TAGSZ : 0), mss,
		    &bd_mss, &bd_flags)) {
			bge_put_txbufs(srp, txbuf_item);
			srp->tx_lso_drop++;
			freemsg(mp);
			return (NULL);
		}
		srp->tx_lso++;
	} else {
		/*
		 * Retrieve checksum offloading info.
		 */
		mac_hcksum_get(mp, NULL, NULL, NULL, NULL, &pflags);
		if ((pflags & HCK_FULLCKSUM) &&
		    ntohs(((struct ether_header *)(void *)pbuf)->ether_type) ==
		    ETHERTYPE_IPV6) {
			switch (bge_tx_cksum_v6(mp, (uint8_t *)pbuf,
			    txbuf->copy_len)) {
			case BGE_CKSUM_DONE:
				pflags &= ~HCK_FULLCKSUM;
				break;
			case BGE_CKSUM_FAIL:
				bge_put_txbufs(srp, txbuf_item);
				srp->tx_cksum_drop++;
				freemsg(mp);
				return (NULL);
			default:
				break;
			}
		}

		/*
		 * Calculate pseudo checksum if needed.
		 */
		if ((pflags & HCK_FULLCKSUM) &&
		    (bgep->chipid.flags & CHIP_FLAG_PARTIAL_CSUM))
			bge_pseudo_cksum((uint8_t *)pbuf);
	}

	/*
	 * Packet buffer is ready to send: get and fill pkt info
	 */
	pkt_slot = bge_atomic_next(&srp->txpkt_next, BGE_SEND_BUF_MAX);
	pktp = &srp->pktp[pkt_slot];
	ASSERT(pktp->txbuf_item == NULL);
	pktp->txbuf_item = txbuf_item;
	pktp->lso_mss = bd_mss;
	pktp->lso_flags = bd_flags;
	pktp->vlan = tagged;
	pktp->vlan_tci = vlan_tci;
	pktp->pflags = pflags;
	atomic_inc_64(&srp->tx_flow);
	ASSERT(pktp->tx_ready == B_FALSE);
	pktp->tx_ready = B_TRUE;

	/*
	 * Filling the h/w bd and trigger the h/w to start transmission
	 */
	bge_send_serial(bgep, srp);

	srp->pushed_bytes += MBLKL(mp);
	srp->tx_pkts++;
	srp->tx_bytes += msgdsize(mp);

	/*
	 * We've copied the contents, the message can be freed right away
	 */
	freemsg(mp);
	return (NULL);
}

static mblk_t *
bge_send(bge_t *bgep, mblk_t *mp)
{
	send_ring_t *ring;

	ring = &bgep->send[0];	/* ring 0 */

	return (bge_ring_tx(ring, mp));
}

uint_t
bge_send_drain(caddr_t arg)
{
	uint_t ring = 0;	/* use ring 0 */
	bge_t *bgep;
	send_ring_t *srp;
	mac_ring_handle_t handle;

	bgep = (void *)arg;
	BGE_TRACE(("bge_send_drain($%p)", (void *)bgep));

	rw_enter(bgep->errlock, RW_READER);
	if (!bgep->rings_live || bgep->bge_chip_state != BGE_CHIP_RUNNING) {
		rw_exit(bgep->errlock);
		return (DDI_INTR_CLAIMED);
	}
	srp = &bgep->send[ring];
	bge_send_serial(bgep, srp);

	/*
	 * Restart transmit on the ring the MAC layer knows, or on the
	 * whole device if the ring was not registered.
	 */
	if (srp->tx_resched_needed &&
	    (srp->tx_flow < srp->tx_buffers_low) &&
	    (bgep->bge_mac_state == BGE_MAC_STARTED)) {
		srp->tx_resched_needed = B_FALSE;
		bgep->tx_resched_needed = B_FALSE;
		handle = srp->ring_handle;
		bgep->tx_resched++;
		rw_exit(bgep->errlock);
		if (handle != NULL)
			mac_tx_ring_update(bgep->mh, handle);
		else
			mac_tx_update(bgep->mh);
	} else {
		rw_exit(bgep->errlock);
	}

	return (DDI_INTR_CLAIMED);
}

/*
 * bge_ring_tx_mac() - send a chain of packets on the transmit ring
 * registered with the MAC layer
 */
mblk_t *
bge_ring_tx_mac(void *arg, mblk_t *mp)
{
	send_ring_t *srp = arg;
	bge_t *bgep = srp->bgep;
	mblk_t *next;

	ASSERT(mp != NULL);

	rw_enter(bgep->errlock, RW_READER);
	if (!bgep->rings_live ||
	    (bgep->bge_mac_state != BGE_MAC_STARTED) ||
	    (bgep->bge_chip_state != BGE_CHIP_RUNNING) ||
	    !(bgep->param_link_up)) {
		freemsgchain(mp);
		mp = NULL;
	}

	while (mp != NULL) {
		next = mp->b_next;
		mp->b_next = NULL;

		if ((mp = bge_ring_tx(srp, mp)) != NULL) {
			mp->b_next = next;
			break;
		}

		mp = next;
	}
	rw_exit(bgep->errlock);

	return (mp);
}

/*
 * bge_m_tx() - send a chain of packets
 */
mblk_t *
bge_m_tx(void *arg, mblk_t *mp)
{
	bge_t *bgep = arg;		/* private device info	*/
	mblk_t *next;

	BGE_TRACE(("bge_m_tx($%p, $%p)", arg, (void *)mp));

	ASSERT(mp != NULL);
	ASSERT(bgep->bge_mac_state == BGE_MAC_STARTED);

	rw_enter(bgep->errlock, RW_READER);
	if (!bgep->rings_live ||
	    (bgep->bge_chip_state != BGE_CHIP_RUNNING) ||
	    !(bgep->param_link_up)) {
		BGE_DEBUG(("bge_m_tx: chip not running or link down"));
		freemsgchain(mp);
		mp = NULL;
	}

	while (mp != NULL) {
		next = mp->b_next;
		mp->b_next = NULL;

		if ((mp = bge_send(bgep, mp)) != NULL) {
			mp->b_next = next;
			break;
		}

		mp = next;
	}
	rw_exit(bgep->errlock);

	return (mp);
}
