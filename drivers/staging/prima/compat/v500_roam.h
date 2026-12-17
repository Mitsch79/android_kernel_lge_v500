/* SPDX-License-Identifier: GPL-2.0-only */
static struct ieee80211_channel *v500_hdd_channel(hdd_adapter_t *adapter, u8 ch)
{
    int freq = ieee80211_channel_to_frequency(ch, ch <= 14 ?
                NL80211_BAND_2GHZ : NL80211_BAND_5GHZ);
    return ieee80211_get_channel(adapter->wdev.wiphy, freq);
}

static void v500_roamed(struct net_device *dev, struct ieee80211_channel *chan,
                        const u8 *bssid, const u8 *req, size_t req_len,
                        const u8 *rsp, size_t rsp_len, gfp_t gfp)
{
    struct cfg80211_roam_info info = {
        .req_ie = req, .req_ie_len = req_len, .resp_ie = rsp,
        .resp_ie_len = rsp_len, .links[0].bssid = bssid, .links[0].channel = chan,
    };
    cfg80211_roamed(dev, &info, gfp);
}
