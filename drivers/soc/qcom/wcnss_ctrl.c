// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016, Linaro Ltd.
 * Copyright (c) 2015, Sony Mobile Communications Inc.
 */
#include <linux/skbuff.h>
#include <linux/sizes.h>
#include <linux/of.h>
void v500_ctrl_online(struct device_node *np);
#include <linux/firmware.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/io.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/rpmsg.h>
#include <linux/soc/qcom/wcnss_ctrl.h>

#define WCNSS_REQUEST_TIMEOUT	(5 * HZ)
#define WCNSS_CBC_TIMEOUT	(10 * HZ)

#define WCNSS_ACK_DONE_BOOTING	1
#define WCNSS_ACK_COLD_BOOTING	2

#define NV_FRAGMENT_SIZE	3072
#define NVBIN_FILE		"wlan/prima/WCNSS_qcom_wlan_nv.bin"

/**
 * struct wcnss_ctrl - driver context
 * @dev:	device handle
 * @channel:	SMD channel handle
 * @ack:	completion for outstanding requests
 * @cbc:	completion for cbc complete indication
 * @ack_status:	status of the outstanding request
 * @probe_work: worker for uploading nv binary
 */
struct wcnss_ctrl {
	struct device *dev;
	struct rpmsg_endpoint *channel;

	struct completion ack;
	struct completion cbc;
	int ack_status;

	u8 major, minor, cal_status;
	u32 cal_bytes, cal_total, cal_seq;
	u8 *cal;
	bool cal_stopped;
	struct sk_buff_head cal_rx;
	struct work_struct cal_work;
	struct completion cal_ack;
	struct work_struct probe_work;
};

/* message types */
enum {
	WCNSS_VERSION_REQ = 0x01000000,
	WCNSS_VERSION_RESP,
	WCNSS_DOWNLOAD_NV_REQ,
	WCNSS_DOWNLOAD_NV_RESP,
	WCNSS_UPLOAD_CAL_REQ,
	WCNSS_UPLOAD_CAL_RESP,
	WCNSS_DOWNLOAD_CAL_REQ,
	WCNSS_DOWNLOAD_CAL_RESP,
	WCNSS_VBAT_LEVEL_IND,
	WCNSS_BUILD_VERSION_REQ,
	WCNSS_BUILD_VERSION_RESP,
	WCNSS_PM_CONFIG_REQ,
	WCNSS_CBC_COMPLETE_IND,
};

/**
 * struct wcnss_msg_hdr - common packet header for requests and responses
 * @type:	packet message type
 * @len:	total length of the packet, including this header
 */
struct wcnss_msg_hdr {
	u32 type;
	u32 len;
} __packed;

/*
 * struct wcnss_version_resp - version request response
 */
struct wcnss_version_resp {
	struct wcnss_msg_hdr hdr;
	u8 major;
	u8 minor;
	u8 version;
	u8 revision;
} __packed;

/**
 * struct wcnss_download_nv_req - firmware fragment request
 * @hdr:	common packet wcnss_msg_hdr header
 * @seq:	sequence number of this fragment
 * @last:	boolean indicator of this being the last fragment of the binary
 * @frag_size:	length of this fragment
 * @fragment:	fragment data
 */
struct wcnss_download_nv_req {
	struct wcnss_msg_hdr hdr;
	u16 seq;
	u16 last;
	u32 frag_size;
	u8 fragment[];
} __packed;

/**
 * struct wcnss_download_nv_resp - firmware download response
 * @hdr:	common packet wcnss_msg_hdr header
 * @status:	boolean to indicate success of the download
 */
struct wcnss_download_nv_resp {
	struct wcnss_msg_hdr hdr;
	u8 status;
} __packed;

/* SPDX-License-Identifier: GPL-2.0-only */
/* LG WCNSS control protocol. The callback runs under the SMD RX lock.
 * Copy a complete fragment before moving the response to process context.
 * Keep calibration private to this board and this boot, including an SSR. */
#define V500_CAL_MAX (64 * 1024)
struct v500_cal_packet {
	struct wcnss_msg_hdr hdr;
	u32 total;
	u16 seq;
	u16 flags;
	u32 len;
	u8 data[];
} __packed;

static DEFINE_MUTEX(v500_cal_lock);
static u8 v500_cal_cache[V500_CAL_MAX];
static u32 v500_cal_len;

static int v500_cal_fragment(struct wcnss_ctrl *w,
			      const struct v500_cal_packet *pkt, unsigned int size)
{
	bool last;

	if (size < sizeof(*pkt) || size > 4096 || pkt->hdr.len != size ||
	    pkt->len != size - sizeof(*pkt) || !pkt->len ||
	    !pkt->total || pkt->total > V500_CAL_MAX)
		return -EINVAL;
	if (!pkt->seq) {
		w->cal_total = pkt->total;
		w->cal_bytes = 0;
		w->cal_seq = 0;
	}
	if (w->cal_seq != pkt->seq || w->cal_total != pkt->total ||
	    w->cal_bytes > pkt->total || pkt->len > pkt->total - w->cal_bytes)
		return -EINVAL;
	last = pkt->flags & BIT(0);
	if (last != (w->cal_bytes + pkt->len == pkt->total))
		return -EINVAL;
	memcpy(w->cal + w->cal_bytes, pkt->data, pkt->len);
	w->cal_seq++;
	w->cal_bytes += pkt->len;
	if (!last)
		return 0;
	mutex_lock(&v500_cal_lock);
	memcpy(v500_cal_cache, w->cal, w->cal_bytes);
	v500_cal_len = w->cal_bytes;
	mutex_unlock(&v500_cal_lock);
	return 1;
}

static void v500_cal_work(struct work_struct *work)
{
	struct wcnss_ctrl *w = container_of(work, struct wcnss_ctrl, cal_work);
	struct wcnss_download_nv_resp rsp = {
		.hdr = { .type = WCNSS_UPLOAD_CAL_RESP, .len = sizeof(rsp) },
	};
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&w->cal_rx))) {
		int ret = v500_cal_fragment(w, (void *)skb->data, skb->len);

		consume_skb(skb);
		if (!ret)
			continue;
		w->cal_seq = w->cal_bytes = w->cal_total = 0;
		rsp.status = ret > 0;
		if (rpmsg_send(w->channel, &rsp, sizeof(rsp)))
			dev_warn(w->dev, "CAL acknowledgement failed\n");
	}
}

static int v500_rx_cal(struct wcnss_ctrl *w, const void *buf, int size)
{
	struct sk_buff *skb;
	unsigned long flags;

	if (!w->cal || size < sizeof(struct wcnss_msg_hdr) || size > 4096)
		return -EINVAL;
	skb = alloc_skb(size, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	skb_put_data(skb, buf, size);
	spin_lock_irqsave(&w->cal_rx.lock, flags);
	if (w->cal_stopped || skb_queue_len(&w->cal_rx) >= 64) {
		spin_unlock_irqrestore(&w->cal_rx.lock, flags);
		kfree_skb(skb);
		return -ENOSPC;
	}
	__skb_queue_tail(&w->cal_rx, skb);
	schedule_work(&w->cal_work);
	spin_unlock_irqrestore(&w->cal_rx.lock, flags);
	return 0;
}

/* Return -ENOENT for a cold boot. LG 1.4 accepts NV; only 1.5+ accepts a
 * prior CAL image. After subsystem restart LG sends CAL alone if available. */
static int v500_send_cal(struct wcnss_ctrl *w)
{
	struct v500_cal_packet *pkt;
	u32 offset = 0;
	int ret = -ENOENT;

	if (!w->cal || w->major < 1 || w->minor < 5)
		return ret;
	mutex_lock(&v500_cal_lock);
	if (!v500_cal_len)
		goto out;
	pkt = kzalloc(sizeof(*pkt) + NV_FRAGMENT_SIZE, GFP_KERNEL);
	if (!pkt) {
		ret = -ENOMEM;
		goto out;
	}
	pkt->hdr.type = WCNSS_DOWNLOAD_CAL_REQ;
	pkt->total = v500_cal_len;
	while (offset < v500_cal_len) {
		pkt->len = min_t(u32, NV_FRAGMENT_SIZE, v500_cal_len - offset);
		pkt->hdr.len = sizeof(*pkt) + pkt->len;
		pkt->flags = (pkt->len == v500_cal_len - offset);
		memcpy(pkt->data, v500_cal_cache + offset, pkt->len);
		ret = rpmsg_send(w->channel, pkt, pkt->hdr.len);
		if (ret)
			break;
		offset += pkt->len;
		pkt->seq++;
	}
	kfree_sensitive(pkt);
out:
	mutex_unlock(&v500_cal_lock);
	if (ret)
		return ret;
	if (!wait_for_completion_timeout(&w->cal_ack, WCNSS_REQUEST_TIMEOUT))
		return -ETIMEDOUT;
	return w->cal_status == 1 ? 0 : -EIO;
}

/**
 * wcnss_ctrl_smd_callback() - handler from SMD responses
 * @rpdev:	remote processor message device pointer
 * @data:	pointer to the incoming data packet
 * @count:	size of the incoming data packet
 * @priv:	unused
 * @addr:	unused
 *
 * Handles any incoming packets from the remote WCNSS_CTRL service.
 */
static int wcnss_ctrl_smd_callback(struct rpmsg_device *rpdev,
				   void *data,
				   int count,
				   void *priv,
				   u32 addr)
{
	struct wcnss_ctrl *wcnss = dev_get_drvdata(&rpdev->dev);
	const struct wcnss_download_nv_resp *nvresp;
	const struct wcnss_version_resp *version;
	const struct wcnss_msg_hdr *hdr = data;

	if (!wcnss || count < (int)sizeof(*hdr))
		return -EINVAL;
	switch (hdr->type) {
	case WCNSS_UPLOAD_CAL_REQ:
		return v500_rx_cal(wcnss, data, count);
	case WCNSS_DOWNLOAD_CAL_RESP:
		if (count != sizeof(*nvresp) || !wcnss->cal)
			return -EINVAL;
		nvresp = data;
		wcnss->cal_status = nvresp->status;
		complete(&wcnss->cal_ack);
		break;
	case WCNSS_VERSION_RESP:
		if (count != sizeof(*version)) {
			dev_err(wcnss->dev,
				"invalid size of version response\n");
			break;
		}

		version = data;
		wcnss->major = version->major;
		wcnss->minor = version->minor;
		dev_info(wcnss->dev, "WCNSS Version %d.%d %d.%d\n",
			 version->major, version->minor,
			 version->version, version->revision);

		complete(&wcnss->ack);
		break;
	case WCNSS_DOWNLOAD_NV_RESP:
		if (count != sizeof(*nvresp)) {
			dev_err(wcnss->dev,
				"invalid size of download response\n");
			break;
		}

		nvresp = data;
		wcnss->ack_status = nvresp->status;
		complete(&wcnss->ack);
		break;
	case WCNSS_CBC_COMPLETE_IND:
		dev_dbg(wcnss->dev, "cold boot complete\n");
		complete(&wcnss->cbc);
		break;
	default:
		dev_info(wcnss->dev, "unknown message type %d\n", hdr->type);
		break;
	}

	return 0;
}

/**
 * wcnss_request_version() - send a version request to WCNSS
 * @wcnss:	wcnss ctrl driver context
 */
static int wcnss_request_version(struct wcnss_ctrl *wcnss)
{
	struct wcnss_msg_hdr msg;
	int ret;

	msg.type = WCNSS_VERSION_REQ;
	msg.len = sizeof(msg);
	ret = rpmsg_send(wcnss->channel, &msg, sizeof(msg));
	if (ret < 0)
		return ret;

	ret = wait_for_completion_timeout(&wcnss->ack, WCNSS_CBC_TIMEOUT);
	if (!ret) {
		dev_err(wcnss->dev, "timeout waiting for version response\n");
		return -ETIMEDOUT;
	}

	return 0;
}

/**
 * wcnss_download_nv() - send nv binary to WCNSS
 * @wcnss:	wcnss_ctrl state handle
 * @expect_cbc:	indicator to caller that an cbc event is expected
 *
 * Returns 0 on success. Negative errno on failure.
 */
static int wcnss_download_nv(struct wcnss_ctrl *wcnss, bool *expect_cbc)
{
	struct wcnss_download_nv_req *req;
	const struct firmware *fw;
	struct device *dev = wcnss->dev;
	const char *nvbin = NVBIN_FILE;
	bool v500 = of_device_is_compatible(dev->of_node, "lge,v500-wcnss");
	const void *data;
	ssize_t left;
	int ret;

	req = kzalloc(sizeof(*req) + NV_FRAGMENT_SIZE, GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	ret = of_property_read_string(dev->of_node, "firmware-name", &nvbin);
	if (ret < 0 && ret != -EINVAL)
		goto free_req;

	ret = request_firmware(&fw, nvbin, dev);
	if (ret < 0) {
		dev_err(dev, "Failed to load nv file %s: %d\n", nvbin, ret);
		goto free_req;
	}

	data = fw->data;
	left = fw->size;
	if (v500) {
		/* AWIFI's WCNSS_CTRL expects the payload after the validity mask. */
		if (left <= sizeof(u32)) {
			ret = -EINVAL;
			goto release_fw;
		}
		data += sizeof(u32);
		left -= sizeof(u32);
		dev_info(dev, "sending %zd bytes of AWIFI NV data\n", left);
	}

	req->hdr.type = WCNSS_DOWNLOAD_NV_REQ;
	req->hdr.len = sizeof(*req) + NV_FRAGMENT_SIZE;

	req->last = 0;
	req->frag_size = NV_FRAGMENT_SIZE;

	req->seq = 0;
	do {
		if (left <= NV_FRAGMENT_SIZE) {
			req->last = wcnss->cal ? BIT(15) | BIT(0) : BIT(0);
			req->frag_size = left;
			req->hdr.len = sizeof(*req) + left;
		}

		memcpy(req->fragment, data, req->frag_size);

		ret = rpmsg_send(wcnss->channel, req, req->hdr.len);
		if (ret < 0) {
			dev_err(dev, "failed to send smd packet\n");
			goto release_fw;
		}

		/* Increment for next fragment */
		req->seq++;

		data += req->frag_size;
		left -= req->frag_size;
	} while (left > 0);

	ret = wait_for_completion_timeout(&wcnss->ack, WCNSS_REQUEST_TIMEOUT);
	if (!ret) {
		dev_err(dev, "timeout waiting for nv upload ack\n");
		ret = -ETIMEDOUT;
	} else {
		if (v500)
			dev_info(dev, "AWIFI NV upload response %d\n", wcnss->ack_status);
		*expect_cbc = wcnss->ack_status == WCNSS_ACK_COLD_BOOTING;
		if (v500 && !*expect_cbc && wcnss->ack_status != WCNSS_ACK_DONE_BOOTING)
			ret = -EIO;
		else
			ret = 0;
	}

release_fw:
	release_firmware(fw);
free_req:
	kfree(req);

	return ret;
}

/**
 * qcom_wcnss_open_channel() - open additional SMD channel to WCNSS
 * @wcnss:	wcnss handle, retrieved from drvdata
 * @name:	SMD channel name
 * @cb:		callback to handle incoming data on the channel
 * @priv:	private data for use in the call-back
 */
struct rpmsg_endpoint *qcom_wcnss_open_channel(void *wcnss, const char *name, rpmsg_rx_cb_t cb, void *priv)
{
	struct rpmsg_channel_info chinfo;
	struct wcnss_ctrl *_wcnss = wcnss;

	strscpy(chinfo.name, name, sizeof(chinfo.name));
	chinfo.src = RPMSG_ADDR_ANY;
	chinfo.dst = RPMSG_ADDR_ANY;

	return rpmsg_create_ept(_wcnss->channel->rpdev, cb, priv, chinfo);
}
EXPORT_SYMBOL(qcom_wcnss_open_channel);

static void wcnss_async_probe(struct work_struct *work)
{
	struct wcnss_ctrl *wcnss = container_of(work, struct wcnss_ctrl, probe_work);
	bool expect_cbc;
	int ret;

	ret = wcnss_request_version(wcnss);
	if (ret < 0)
		return;

	if (wcnss->cal) {
		if (wcnss->major < 1 || wcnss->minor < 4)
			goto children;
		ret = v500_send_cal(wcnss);
		if (!ret)
			goto children;
		if (ret != -ENOENT) {
			dev_err(wcnss->dev, "CAL restore failed: %d\n", ret);
			return;
		}
	}
	ret = wcnss_download_nv(wcnss, &expect_cbc);
	if (ret < 0)
		return;

	/* Wait for pending cold boot completion if indicated by the nv downloader */
	if (expect_cbc) {
		ret = wait_for_completion_timeout(&wcnss->cbc, WCNSS_REQUEST_TIMEOUT);
		if (!ret) {
			dev_err(wcnss->dev, "expected cold boot completion\n");
			if (wcnss->cal)
				return;
		}
	}

children:
	of_platform_populate(wcnss->dev->of_node, NULL, NULL, wcnss->dev);
}

static int wcnss_ctrl_probe(struct rpmsg_device *rpdev)
{
	struct wcnss_ctrl *wcnss;

	wcnss = devm_kzalloc(&rpdev->dev, sizeof(*wcnss), GFP_KERNEL);
	if (!wcnss)
		return -ENOMEM;

	wcnss->dev = &rpdev->dev;
	wcnss->channel = rpdev->ept;

	if (of_device_is_compatible(rpdev->dev.of_node, "lge,v500-wcnss")) {
		struct device_node *np;

		wcnss->cal = devm_kzalloc(wcnss->dev, V500_CAL_MAX, GFP_KERNEL);
		if (!wcnss->cal)
			return -ENOMEM;
		init_completion(&wcnss->cal_ack);
		skb_queue_head_init(&wcnss->cal_rx);
		INIT_WORK(&wcnss->cal_work, v500_cal_work);
		np = of_parse_phandle(rpdev->dev.of_node, "qcom,mmio", 0);
		v500_ctrl_online(np);
		of_node_put(np);
	}

	init_completion(&wcnss->ack);
	init_completion(&wcnss->cbc);
	INIT_WORK(&wcnss->probe_work, wcnss_async_probe);

	dev_set_drvdata(&rpdev->dev, wcnss);

	schedule_work(&wcnss->probe_work);

	return 0;
}

static void wcnss_ctrl_remove(struct rpmsg_device *rpdev)
{
	struct wcnss_ctrl *wcnss = dev_get_drvdata(&rpdev->dev);

	cancel_work_sync(&wcnss->probe_work);
	if (wcnss->cal) {
		unsigned long flags;

		spin_lock_irqsave(&wcnss->cal_rx.lock, flags);
		wcnss->cal_stopped = true;
		spin_unlock_irqrestore(&wcnss->cal_rx.lock, flags);
		cancel_work_sync(&wcnss->cal_work);
		skb_queue_purge(&wcnss->cal_rx);
	}
	of_platform_depopulate(&rpdev->dev);
}

static const struct of_device_id wcnss_ctrl_of_match[] = {
	{ .compatible = "qcom,wcnss", },
	{}
};
MODULE_DEVICE_TABLE(of, wcnss_ctrl_of_match);

static struct rpmsg_driver wcnss_ctrl_driver = {
	.probe = wcnss_ctrl_probe,
	.remove = wcnss_ctrl_remove,
	.callback = wcnss_ctrl_smd_callback,
	.drv  = {
		.name  = "qcom_wcnss_ctrl",
		.owner = THIS_MODULE,
		.of_match_table = wcnss_ctrl_of_match,
	},
};

module_rpmsg_driver(wcnss_ctrl_driver);

MODULE_DESCRIPTION("Qualcomm WCNSS control driver");
MODULE_LICENSE("GPL v2");
