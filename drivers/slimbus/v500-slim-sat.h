/* SPDX-License-Identifier: GPL-2.0-only */

#define QCOM_SAT_CAPABILITY 0x00
#define QCOM_SAT_REPORT 0x01
#define QCOM_SAT_ADDR_QUERY 0x0d
#define QCOM_SAT_ADDR_REPLY 0x0e
#define QCOM_SAT_DEFINE 0x20
#define QCOM_SAT_DEFINE_ACTIVATE 0x21
#define QCOM_SAT_CHANNEL_CONTROL 0x23
#define QCOM_SAT_RECONFIGURE 0x24
#define QCOM_SAT_ACK 0x25
#define QCOM_SAT_BANDWIDTH 0x28
#define QCOM_SAT_CONNECT_SOURCE 0x2c
#define QCOM_SAT_CONNECT_SINK 0x2d
#define QCOM_SAT_DISCONNECT 0x2e
#define QCOM_SAT_ACK_SUCCESS 0x20
#define QCOM_SAT_ID_FIRST 3
#define QCOM_SAT_MESSAGE_SLOTS (8 * 48 - 16 - 2)
#define QCOM_PGD_CFG_V1 0x1000
#define QCOM_PGD_OWN_EE1_V1 0x1024
#define QCOM_SAT_NEXT_SUBFRAME 0x45
#define QCOM_SAT_NEXT_CLOCK_GEAR 0x46
#define QCOM_SAT_SUBFRAME_8_OF_32 0x19
#define QCOM_SAT_RX_GEAR 7
#define QCOM_SAT_DUPLEX_GEAR 8
#define QCOM_SAT_48KHZ_RATE (3 | SLIM_CHANNEL_CONTENT_FL)
#define QCOM_SAT_PCM16_SLOTS 4

static const u8 qcom_sat_channels[] = { 138, 139, 134 };

static int qcom_sat_send(struct qcom_slim_ctrl *ctrl, u8 type, u8 code,
			 u8 address, u8 *payload, u8 length)
{
	struct slim_val_inf message = { .num_bytes = length, .wbuf = payload };
	struct slim_msg_txn txn = {
		.mt = type,
		.mc = code,
		.dt = SLIM_MSG_DEST_LOGICALADDR,
		.rl = length + 4,
		.la = address,
		.msg = &message,
	};

	return slim_do_transfer(&ctrl->ctrl, &txn);
}

static int qcom_sat_send_user(struct qcom_slim_ctrl *ctrl, u8 code,
			      u8 address, u8 *payload, u8 length)
{
	return qcom_sat_send(ctrl, SLIM_MSG_MT_SRC_REFERRED_USER, code, address,
			     payload, length);
}

static bool qcom_sat_wcd_channel(u8 channel)
{
	return channel == 134 || channel == 138 || channel == 139;
}

static int qcom_sat_channel_mask(const u8 *channels, u8 count)
{
	u8 mask = 0;
	unsigned int index;

	if (!count || count > 3)
		return -EINVAL;
	while (count) {
		for (index = 0; index < ARRAY_SIZE(qcom_sat_channels); index++) {
			if (channels[count - 1] == qcom_sat_channels[index])
				break;
		}
		if (index == ARRAY_SIZE(qcom_sat_channels))
			return -EINVAL;
		mask |= BIT(index);
		count--;
	}
	return mask;
}

static int qcom_sat_broadcast(struct qcom_slim_ctrl *ctrl, u8 code, u8 *bytes, u8 size)
{
	struct slim_val_inf message = { .num_bytes = size, .wbuf = bytes };
	DEFINE_SLIM_BCAST_TXN(txn, code, size + 3, SLIM_LA_MANAGER, &message);

	return slim_do_transfer(&ctrl->ctrl, &txn);
}

static int qcom_sat_define_slot(struct qcom_slim_ctrl *ctrl, unsigned int index, u8 gear)
{
	/* For 48 kHz, the root multiplier is 3 * 2^2. */
	unsigned int exponent = 2 + SLIM_MAX_CLK_GEAR - gear;
	unsigned int offset = 8 + index * QCOM_SAT_PCM16_SLOTS;
	unsigned int distribution = 0xc00 | ((((offset << exponent) & 0x1ff) | 0x200) >> exponent);
	u8 channel = qcom_sat_channels[index];
	u8 definition[] = { channel, distribution, distribution >> 8, QCOM_SAT_PCM16_SLOTS };
	return qcom_sat_broadcast(ctrl, SLIM_MSG_MC_NEXT_DEFINE_CHANNEL,
				  definition, sizeof(definition));
}

static int qcom_sat_schedule_channel(struct qcom_slim_ctrl *ctrl, unsigned int index, u8 gear)
{
	u8 channel = qcom_sat_channels[index];
	u8 content[] = { channel, QCOM_SAT_48KHZ_RATE, 0, QCOM_SAT_PCM16_SLOTS };
	int ret;

	ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_NEXT_DEFINE_CONTENT, content, sizeof(content));
	if (ret)
		return ret;
	ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_NEXT_ACTIVATE_CHANNEL, &channel, sizeof(channel));
	if (ret)
		return ret;
	return qcom_sat_define_slot(ctrl, index, gear);
}

static int qcom_sat_commit(struct qcom_slim_ctrl *ctrl, bool promote)
{
	u8 subframe = ctrl->sat_requested ? QCOM_SAT_SUBFRAME_8_OF_32 : 0;
	u8 gear = SLIM_MAX_CLK_GEAR;
	unsigned int index;
	int ret;

	/* A live RX-only schedule must be sent even when the channel
	 * mask stays unchanged. Start stereo on gear 7, duplex on 8.
	 * The controller's ordered RX queue serializes the two callers.
	 */
	if (promote) {
		if (!ctrl->audio_satellite || ctrl->sat_requested != 3 ||
		    ctrl->sat_active != 3 || ctrl->ctrl.clkgear != QCOM_SAT_RX_GEAR)
			return -EAGAIN;
		gear = QCOM_SAT_DUPLEX_GEAR;
	} else {
		if (ctrl->sat_requested == ctrl->sat_active)
			return 0;
		if (ctrl->sat_requested)
			gear = (ctrl->sat_requested & BIT(2)) ?
				QCOM_SAT_DUPLEX_GEAR : QCOM_SAT_RX_GEAR;
	}

	/* Keep stereo at gear 8 when TX7 disconnects. */
	if (!promote && ctrl->sat_active == 7 && ctrl->sat_requested == 3 &&
	    ctrl->ctrl.clkgear == QCOM_SAT_DUPLEX_GEAR)
		gear = QCOM_SAT_DUPLEX_GEAR;

	mutex_lock(&ctrl->ctrl.sched.m_reconf);
	ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_BEGIN_RECONFIGURATION, NULL, 0);
	if (ret)
		goto unlock;
	ret = qcom_sat_broadcast(ctrl, QCOM_SAT_NEXT_SUBFRAME, &subframe, sizeof(subframe));
	if (ret)
		goto unlock;
	if (gear != ctrl->ctrl.clkgear) {
		ret = qcom_sat_broadcast(ctrl, QCOM_SAT_NEXT_CLOCK_GEAR, &gear, sizeof(gear));
		if (ret)
			goto unlock;
	}
	for (index = 0; index < ARRAY_SIZE(qcom_sat_channels); index++) {
		u8 channel = qcom_sat_channels[index];

		if (ctrl->sat_requested & BIT(index))
			ret = qcom_sat_schedule_channel(ctrl, index, gear);
		else if (ctrl->sat_active & BIT(index))
			ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_NEXT_REMOVE_CHANNEL,
						 &channel, sizeof(channel));
		if (ret)
			goto unlock;
	}
	ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_RECONFIGURE_NOW, NULL, 0);
	if (!ret) {
		ctrl->sat_active = ctrl->sat_requested;
		ctrl->ctrl.clkgear = gear;
	}
	dev_info(ctrl->dev, "SLIMbus v4 schedule mask %#x gear %u: %d\n",
		 ctrl->sat_requested, gear, ret);

unlock:
	mutex_unlock(&ctrl->ctrl.sched.m_reconf);
	return ret;
}

static bool qcom_is_satellite(const struct slim_eaddr *address)
{
	return address->manf_id == 0x217 && (address->prod_code & 0xff) != 0x10 &&
		address->dev_index >= QCOM_SAT_ID_FIRST && address->dev_index <= 4;
}

static void qcom_sat_present(struct qcom_slim_ctrl *ctrl, struct slim_eaddr *address)
{
	struct slim_device *device;
	unsigned int index;
	u8 capability[] = { 0xd9, 0xc5, 1, 1 };
	u8 logical;
	int ret;

	if (!qcom_is_satellite(address))
		return;
	device = slim_get_device(&ctrl->ctrl, address);
	if (IS_ERR(device))
		return;
	logical = device->is_laddr_valid ? device->laddr : SLIM_LA_MANAGER;
	put_device(&device->dev);
	if (logical == SLIM_LA_MANAGER)
		return;

	index = address->dev_index - QCOM_SAT_ID_FIRST;
	ctrl->sat_la[index] = logical;
	ret = qcom_sat_send_user(ctrl, QCOM_SAT_CAPABILITY, logical, capability,
				 sizeof(capability));
	dev_info(ctrl->dev, "SLIMbus satellite %04x/%u at %#x, manager capability: %d\n",
		 address->prod_code, address->dev_index, logical, ret);
}

static int qcom_sat_reply_address(struct qcom_slim_ctrl *ctrl, u8 logical,
				  const u8 *payload)
{
	struct slim_eaddr address = {
		/* v4 sends the enumeration bytes in reverse wire order. */
		.manf_id = (payload[6] << 8) | payload[5],
		.prod_code = (payload[4] << 8) | payload[3],
		.dev_index = payload[2],
		.instance = payload[1],
	};
	struct slim_device *device;
	u8 reply[8] = { payload[0] };

	device = slim_get_device(&ctrl->ctrl, &address);
	if (!IS_ERR(device)) {
		if (device->is_laddr_valid) {
			memcpy(reply + 1, payload + 1, 6);
			reply[7] = device->laddr;
		}
		put_device(&device->dev);
	}
	return qcom_sat_send_user(ctrl, QCOM_SAT_ADDR_REPLY, logical, reply, sizeof(reply));
}

static void qcom_sat_process(struct qcom_slim_ctrl *ctrl,
			     const struct qcom_slim_sat_message *message)
{
	const u8 *bytes = message->data;
	u8 code = SLIM_HEADER_GET_MC(bytes[1]);
	u8 logical = bytes[2];
	u8 ack[2];
	u8 command, port[2];
	int channels;
	int ret = 0;

	if (logical == SLIM_LA_MANAGER ||
	    (logical != ctrl->sat_la[0] && logical != ctrl->sat_la[1]))
		return;

	switch (code) {
	case QCOM_SAT_REPORT:
		dev_info(ctrl->dev, "SLIMbus satellite %#x acknowledged capability\n", logical);
		return;
	case QCOM_SAT_ADDR_QUERY:
		if (message->len < 10)
			return;
		ret = qcom_sat_reply_address(ctrl, logical, bytes + 3);
		dev_info(ctrl->dev, "SLIMbus satellite address query: %d\n", ret);
		return;
	case QCOM_SAT_CONNECT_SOURCE:
	case QCOM_SAT_CONNECT_SINK:
		if (message->len < 7)
			return;
		ack[0] = bytes[6];
		port[0] = bytes[4] & 0x1f;
		port[1] = bytes[5];
		command = code == QCOM_SAT_CONNECT_SOURCE ? SLIM_MSG_MC_CONNECT_SOURCE :
			  SLIM_MSG_MC_CONNECT_SINK;
		if (qcom_sat_wcd_channel(port[1]))
			ret = qcom_sat_send(ctrl, SLIM_MSG_MT_CORE, command, bytes[3],
					    port, 2);
		else
			ret = -EINVAL;
		break;
	case QCOM_SAT_DISCONNECT:
		if (message->len < 6)
			return;
		ack[0] = bytes[5];
		port[0] = bytes[4] & 0x1f;
		ret = qcom_sat_send(ctrl, SLIM_MSG_MT_CORE, SLIM_MSG_MC_DISCONNECT_PORT,
				    bytes[3], port, 1);
		break;
	case QCOM_SAT_DEFINE:
	case QCOM_SAT_DEFINE_ACTIVATE:
		if (message->len < 9)
			return;
		ack[0] = bytes[7];
		channels = qcom_sat_channel_mask(bytes + 8, message->len - 8);
		if (channels < 0) {
			ret = channels;
			break;
		}
		ctrl->sat_defined |= channels;
		if (code == QCOM_SAT_DEFINE_ACTIVATE)
			ctrl->sat_requested |= channels;
		break;
	case QCOM_SAT_CHANNEL_CONTROL:
		if (message->len < 6)
			return;
		ack[0] = bytes[4];
		channels = qcom_sat_channel_mask(bytes + 5, message->len - 5);
		command = bytes[3] >> 6;
		if (channels < 0 || (channels & ~ctrl->sat_defined) || command == 3) {
			ret = -EINVAL;
			break;
		}
		if (command == 0)
			ctrl->sat_requested |= channels;
		else
			ctrl->sat_requested &= ~channels;
		break;
	case QCOM_SAT_RECONFIGURE:
		ack[0] = bytes[3];
		ret = qcom_sat_commit(ctrl, false);
		break;
	case QCOM_SAT_BANDWIDTH:
		if (message->len < 6)
			return;
		ack[0] = bytes[5];
		/* The codec reserves 8 control slots per 32-slot subframe. */
		if (((bytes[4] << 3) | (bytes[3] >> 5)) > QCOM_SAT_MESSAGE_SLOTS)
			ret = -ENOSPC;
		break;
	default:
		dev_dbg_ratelimited(ctrl->dev, "unknown satellite message %#x from %#x\n",
				    code, logical);
		return;
	}

	ack[1] = ret ? 0 : QCOM_SAT_ACK_SUCCESS;
	dev_info(ctrl->dev, "SLIMbus satellite %#x request %#x transaction %#x: %d\n",
		 logical, code, ack[0], ret);
	ret = qcom_sat_send_user(ctrl, QCOM_SAT_ACK, logical, ack, sizeof(ack));
	if (ret)
		dev_warn_ratelimited(ctrl->dev, "SLIMbus satellite acknowledgement failed: %d\n",
				     ret);
}

/* LG's second group activation is after
 * CONNECT_SOURCE/SINK, without changing slots, ownership or clock gear.
 */
int v500_sat_group(struct slim_controller *bus, bool playback);
int v500_sat_group(struct slim_controller *bus, bool playback)
{
	struct qcom_slim_ctrl *ctrl = container_of(bus, struct qcom_slim_ctrl, ctrl);
	u8 mask = playback ? 3 : 4;
	int ret = -EINVAL, i;

	mutex_lock(&bus->sched.m_reconf);
	if (!ctrl->audio_satellite || ctrl->sat_requested != ctrl->sat_active ||
	    (ctrl->sat_active & mask) != mask ||
	    (bus->clkgear != QCOM_SAT_RX_GEAR && bus->clkgear != QCOM_SAT_DUPLEX_GEAR))
		goto end;
	ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_BEGIN_RECONFIGURATION, NULL, 0);
	if (ret)
		goto end;
	for (i = 0; i < ARRAY_SIZE(qcom_sat_channels); i++) {
		u8 data[] = { qcom_sat_channels[i], QCOM_SAT_48KHZ_RATE, 0, QCOM_SAT_PCM16_SLOTS };

		if (!(mask & BIT(i)))
			continue;
		ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_NEXT_DEFINE_CONTENT,
					 data, sizeof(data));
		if (!ret)
			ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_NEXT_ACTIVATE_CHANNEL,
						 data, 1);
		if (ret)
			break;
	}
	/* LG sends NEXT_DEFINE_CHANNEL when def < ref. After
	 * CONNECT_SOURCE, TX7 has two users and one committed definition.
	 * Reuse the current slot and gear. Leave RX intact.
	 */
	if (!ret && !playback)
		ret = qcom_sat_define_slot(ctrl, 2, bus->clkgear);
	if (!ret)
		ret = qcom_sat_broadcast(ctrl, SLIM_MSG_MC_RECONFIGURE_NOW, NULL, 0);
end:
	mutex_unlock(&bus->sched.m_reconf);
	return ret;
}

/* Only the sole V500 stereo stream publishes a controller. Never
 * perform a sleeping bus transfer under the ALSA stream lock. Unpublish
 * and drain the work before the codec disconnects its playback ports.
 */
static DEFINE_SPINLOCK(v500_playback_lock);
static struct qcom_slim_ctrl *v500_playback_ctrl;
static bool v500_playback_pending;

static void v500_playback_switch(struct work_struct *work)
{
	struct qcom_slim_ctrl *ctrl;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&v500_playback_lock, flags);
	ctrl = v500_playback_pending ? v500_playback_ctrl : NULL;
	v500_playback_pending = false;
	spin_unlock_irqrestore(&v500_playback_lock, flags);
	if (!ctrl)
		return;
	ret = qcom_sat_commit(ctrl, true);
	if (ret && ret != -EAGAIN)
		dev_warn_ratelimited(ctrl->dev, "SLIMbus live gear change failed: %d\n", ret);
}

static DECLARE_WORK(v500_playback_work, v500_playback_switch);

void v500_playback_session(struct slim_controller *bus, bool active);
void v500_playback_session(struct slim_controller *bus, bool active)
{
	struct qcom_slim_ctrl *ctrl = container_of(bus, struct qcom_slim_ctrl, ctrl);
	unsigned long flags;

	spin_lock_irqsave(&v500_playback_lock, flags);
	v500_playback_pending = false;
	v500_playback_ctrl = active ? ctrl : NULL;
	spin_unlock_irqrestore(&v500_playback_lock, flags);
	if (!active)
		cancel_work_sync(&v500_playback_work);
}

void v500_playback_trigger(bool start);
void v500_playback_trigger(bool start)
{
	unsigned long flags;

	spin_lock_irqsave(&v500_playback_lock, flags);
	if (!start) {
		v500_playback_pending = false;
	} else if (v500_playback_ctrl && !v500_playback_pending) {
		v500_playback_pending = true;
		queue_work(v500_playback_ctrl->rxwq, &v500_playback_work);
	}
	spin_unlock_irqrestore(&v500_playback_lock, flags);
}
