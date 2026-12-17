// SPDX-License-Identifier: GPL-2.0-only
/* WCTS already serializes control messages. Keep its deferred FIFO and use the
 * Qualcomm RPMsg data path for the WLAN_CTRL packets, never for Wi-Fi payloads. */
#include <linux/rpmsg.h>
#include <linux/skbuff.h>
#include <linux/soc/qcom/wcnss_ctrl.h>
#include <linux/wcnss_wlan.h>
#include <msm_smd.h>

struct v500_smd {
	struct rpmsg_endpoint *ept;
	struct sk_buff_head rx;
	void *priv;
	void (*notify)(void *, unsigned);
	struct delayed_work space;
	bool open, want_space;
};

/* The SMD backend knows the FIFO size. Its generic poll interface only says
 * whether a packet header fits, which is not sufficient for the LG writer. */
int v500_smd_payload_space(struct rpmsg_endpoint *ept);

static void v500_smd_space(struct work_struct *work)
{
	struct v500_smd *ch = container_of(to_delayed_work(work),
					   struct v500_smd, space);

	if (!READ_ONCE(ch->open) || !READ_ONCE(ch->want_space))
		return;
	if (smd_write_avail(ch) > 0)
		ch->notify(ch->priv, SMD_EVENT_DATA);
	if (READ_ONCE(ch->want_space))
		schedule_delayed_work(&ch->space, msecs_to_jiffies(10));
}

static int v500_smd_receive(struct rpmsg_device *rpdev, void *data,
			    int len, void *priv, u32 src)
{
	struct v500_smd *ch = priv;
	struct sk_buff *skb;

	if (len <= 0 || len > U16_MAX)
		return -EMSGSIZE;
	if (skb_queue_len(&ch->rx) >= 128)
		return -ENOSPC;
	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	skb_put_data(skb, data, len);
	skb_queue_tail(&ch->rx, skb);
	if (smp_load_acquire(&ch->open))
		ch->notify(ch->priv, SMD_EVENT_DATA);
	return 0;
}

int smd_named_open_on_edge(const char *name, unsigned edge,
			   smd_channel_t **out, void *priv,
			   void (*notify)(void *, unsigned))
{
	struct device *dev = wcnss_wlan_get_device();
	struct v500_smd *ch;

	if (!dev || !dev->parent)
		return -ENODEV;
	if (!notify || !out || !name || strcmp(name, "WLAN_CTRL") ||
	    edge != SMD_APPS_WCNSS)
		return -EINVAL;
	ch = kzalloc(sizeof(*ch), GFP_KERNEL);
	if (!ch)
		return -ENOMEM;
	ch->priv = priv;
	ch->notify = notify;
	skb_queue_head_init(&ch->rx);
	INIT_DELAYED_WORK(&ch->space, v500_smd_space);
	ch->ept = qcom_wcnss_open_channel(dev_get_drvdata(dev->parent),
					  name, v500_smd_receive, ch);
	if (IS_ERR_OR_NULL(ch->ept)) {
		int ret = ch->ept ? PTR_ERR(ch->ept) : -ENODEV;

		skb_queue_purge(&ch->rx);
		kfree(ch);
		return ret;
	}
	*out = ch;
	ch->notify(priv, SMD_EVENT_OPEN);
	smp_store_release(&ch->open, true);
	if (!skb_queue_empty(&ch->rx))
		ch->notify(priv, SMD_EVENT_DATA);
	return 0;
}

int smd_cur_packet_size(smd_channel_t *ch)
{
	unsigned long flags;
	struct sk_buff *skb;
	int size;

	spin_lock_irqsave(&ch->rx.lock, flags);
	skb = skb_peek(&ch->rx);
	size = skb ? skb->len : 0;
	spin_unlock_irqrestore(&ch->rx.lock, flags);
	return size;
}

int smd_read_avail(smd_channel_t *ch)
{
	return smd_cur_packet_size(ch);
}

int smd_read(smd_channel_t *ch, void *dest, int len)
{
	struct sk_buff *skb = skb_dequeue(&ch->rx);

	if (!skb)
		return 0;
	if (!dest || len < 0 || len != skb->len) {
		skb_queue_head(&ch->rx, skb);
		return -EMSGSIZE;
	}
	memcpy(dest, skb->data, len);
	consume_skb(skb);
	return len;
}

int smd_write_avail(smd_channel_t *ch)
{
	return v500_smd_payload_space(ch->ept);
}

int smd_write(smd_channel_t *ch, const void *buf, int len)
{
	int ret;

	if (!buf || len <= 0 || !READ_ONCE(ch->open))
		return -1;
	ret = rpmsg_trysend(ch->ept, (void *)buf, len);
	/* Prima uses 0 to queue a complete frame and -1 for a transport error. */
	return ret == -EAGAIN ? 0 : ret ? -1 : len;
}

void smd_enable_read_intr(smd_channel_t *ch)
{
	WRITE_ONCE(ch->want_space, true);
	schedule_delayed_work(&ch->space, 1);
}

void smd_disable_read_intr(smd_channel_t *ch)
{
	WRITE_ONCE(ch->want_space, false);
	cancel_delayed_work(&ch->space);
}

int smd_close(smd_channel_t *ch)
{
	WRITE_ONCE(ch->open, false);
	WRITE_ONCE(ch->want_space, false);
	cancel_delayed_work_sync(&ch->space);
	rpmsg_destroy_ept(ch->ept);
	skb_queue_purge(&ch->rx);
	ch->notify(ch->priv, SMD_EVENT_REOPEN_READY);
	kfree(ch);
	return 0;
}
