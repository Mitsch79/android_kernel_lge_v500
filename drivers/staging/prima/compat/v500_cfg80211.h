/* SPDX-License-Identifier: GPL-2.0-only */
/* WCN3660 is single-link. Preserve the LG station, key and TDLS workflows. */
static struct wireless_dev *v500_add_virtual_intf(struct wiphy *w, const char *name,
        unsigned char assign_type, enum nl80211_iftype type, struct vif_params *p)
{
    u32 flags = 0;
    if (type == NL80211_IFTYPE_P2P_DEVICE)
        return v500_p2p_add(w, p);
    return wlan_hdd_add_virtual_intf(w, name, type, &flags, p);
}

static int v500_change_virtual_intf(struct wiphy *w, struct net_device *d,
        enum nl80211_iftype type, struct vif_params *p)
{
    u32 flags = 0;
    if (((hdd_context_t *)wiphy_priv(w))->v500_p2p_dev == d)
        return -EBUSY;
    return wlan_hdd_cfg80211_change_iface(w, d, type, &flags, p);
}

static int v500_stop_ap(struct wiphy *w, struct net_device *d, unsigned int link)
{
    if (link) return -EOPNOTSUPP;
    return wlan_hdd_cfg80211_stop_ap(w, d);
}

static int v500_add_key(struct wiphy *w, struct net_device *d, int link,
        u8 idx, bool pair, const u8 *mac, struct key_params *p)
{
    if (link > 0) return -EOPNOTSUPP;
    return wlan_hdd_cfg80211_add_key(w, d, idx, pair, mac, p);
}

static int v500_get_key(struct wiphy *w, struct net_device *d, int link,
        u8 idx, bool pair, const u8 *mac, void *arg,
        void (*cb)(void *, struct key_params *))
{
    if (link > 0) return -EOPNOTSUPP;
    return wlan_hdd_cfg80211_get_key(w, d, idx, pair, mac, arg, cb);
}

static int v500_del_key(struct wiphy *w, struct net_device *d, int link,
        u8 idx, bool pair, const u8 *mac)
{
    if (link > 0) return -EOPNOTSUPP;
    return wlan_hdd_cfg80211_del_key(w, d, idx, pair, mac);
}

static int v500_set_default_key(struct wiphy *w, struct net_device *d, int link,
        u8 idx, bool uc, bool mc)
{
    if (link > 0) return -EOPNOTSUPP;
    return wlan_hdd_cfg80211_set_default_key(w, d, idx, uc, mc);
}

static int v500_set_default_mgmt_key(struct wiphy *w, struct net_device *d,
        int link, u8 idx)
{
    if (link > 0) return -EOPNOTSUPP;
    return wlan_hdd_set_default_mgmt_key(w, d, idx);
}

static int v500_set_tx_power(struct wiphy *w, struct wireless_dev *wd,
        enum nl80211_tx_power_setting type, int mbm)
{
    return wlan_hdd_cfg80211_set_txpower(w, type, mbm);
}

static int v500_get_tx_power(struct wiphy *w, struct wireless_dev *wd, int *dbm)
{
    return wlan_hdd_cfg80211_get_txpower(w, dbm);
}

static int v500_remain_on_channel(struct wiphy *w, struct wireless_dev *wd,
        struct ieee80211_channel *c, unsigned int ms, u64 *cookie)
{
    return wlan_hdd_cfg80211_remain_on_channel(w, wd, c, NL80211_CHAN_NO_HT, ms, cookie);
}

static int v500_mgmt_tx(struct wiphy *w, struct wireless_dev *wd,
        struct cfg80211_mgmt_tx_params *p, u64 *cookie)
{
    return wlan_hdd_action(w, wd, p->chan, p->offchan, NL80211_CHAN_NO_HT, false,
                           p->wait, p->buf, p->len, p->no_cck, p->dont_wait_for_ack, cookie);
}

static int v500_get_station(struct wiphy *w, struct net_device *d, const u8 *mac,
        struct station_info *info)
{
    u8 peer[ETH_ALEN];
    ether_addr_copy(peer, mac);
    return wlan_hdd_cfg80211_get_station(w, d, peer, info);
}

static int v500_del_station(struct wiphy *w, struct net_device *d,
        struct station_del_parameters *p)
{
    u8 peer[ETH_ALEN];
    if (p->mac) ether_addr_copy(peer, p->mac);
    return wlan_hdd_cfg80211_del_station(w, d, p->mac ? peer : NULL);
}

static int v500_change_station(struct wiphy *w, struct net_device *d, const u8 *mac,
        struct station_parameters *p)
{
    u8 peer[ETH_ALEN];
    ether_addr_copy(peer, mac);
    return wlan_hdd_change_station(w, d, peer, p);
}

#ifdef FEATURE_WLAN_TDLS
static int v500_add_station(struct wiphy *w, struct net_device *d, const u8 *mac,
        struct station_parameters *p)
{
    u8 peer[ETH_ALEN];
    ether_addr_copy(peer, mac);
    return wlan_hdd_cfg80211_add_station(w, d, peer, p);
}

static int v500_tdls_mgmt(struct wiphy *w, struct net_device *d, const u8 *mac,
        u8 action, u8 token, u16 status, u32 cap, bool initiator,
        const u8 *buf, size_t len)
{
    u8 peer[ETH_ALEN];
    ether_addr_copy(peer, mac);
    return wlan_hdd_cfg80211_tdls_mgmt(w, d, peer, action, token, status, buf, len);
}

static int v500_tdls_oper(struct wiphy *w, struct net_device *d, const u8 *mac,
        enum nl80211_tdls_operation op)
{
    u8 peer[ETH_ALEN];
    ether_addr_copy(peer, mac);
    return wlan_hdd_cfg80211_tdls_oper(w, d, peer, op);
}
#endif

static int v500_sched_scan_stop(struct wiphy *w, struct net_device *d, u64 reqid)
{
    return wlan_hdd_cfg80211_sched_scan_stop(w, d);
}
