/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef V500_MPM_HSFS_ROUTES_H
#define V500_MPM_HSFS_ROUTES_H

enum mpm_hsfs_domain {
	MPM_HSFS_UNKNOWN,
	MPM_HSFS_TLMM,
	MPM_HSFS_GIC,
};

enum mpm_hsfs_pm8821_path {
	MPM_HSFS_PM8821_UNKNOWN,
	MPM_HSFS_PM8821_GPIO76_LOW,
	MPM_HSFS_PM8821_GIC_SPI15_HIGH,
};

#define MPM_HSFS_PM8821_HWIRQ (32U + 15U)

static enum mpm_hsfs_pm8821_path
mpm_hsfs_pm8821_path(enum mpm_hsfs_domain domain, unsigned int hwirq,
		     unsigned int trigger)
{
	if (domain == MPM_HSFS_GIC && hwirq == MPM_HSFS_PM8821_HWIRQ &&
	    trigger == IRQ_TYPE_LEVEL_HIGH)
		return MPM_HSFS_PM8821_GIC_SPI15_HIGH;
	if (domain == MPM_HSFS_TLMM && hwirq == 76 && trigger == IRQ_TYPE_LEVEL_LOW)
		return MPM_HSFS_PM8821_GPIO76_LOW;
	return MPM_HSFS_PM8821_UNKNOWN;
}

struct mpm_hsfs_route {
	enum mpm_hsfs_domain domain;
	unsigned int hwirq;
	unsigned int trigger;
};

/*
 * APQ8064 mapping in LG's devices-8064.c and the enabled routes captured on
 * V500 #4 in HSFS_OPEN. Ignore DETECT/POLARITY for disabled legacy pins.
 * The PM8821 native GIC SPI15 is a separate legacy bypass, not MPM pin 7.
 * HW IRQ numbers for a GIC SPI include the 32 SGI/PPI slots.
 */
static const struct mpm_hsfs_route mpm_hsfs_routes[MPM_PINS] = {
	[MPM_PIN_PM8921] = { MPM_HSFS_TLMM, 74, IRQ_TYPE_LEVEL_LOW },
	[MPM_PIN_PM8821] = { MPM_HSFS_TLMM, 76, IRQ_TYPE_LEVEL_HIGH }, /* GPIO76 only */
	[MPM_PIN_HALL] = { MPM_HSFS_TLMM, 7, IRQ_TYPE_EDGE_FALLING },
	[MPM_PIN_USB1] = { MPM_HSFS_GIC, 32 + 100, IRQ_TYPE_LEVEL_LOW },
	[MPM_PIN_CODEC] = { MPM_HSFS_TLMM, 42, IRQ_TYPE_LEVEL_HIGH },
	[MPM_PIN_HEADSET] = { MPM_HSFS_TLMM, 38, IRQ_TYPE_EDGE_FALLING },
	[MPM_PIN_TOUCH] = { MPM_HSFS_TLMM, 6, IRQ_TYPE_EDGE_FALLING },
};

static int mpm_hsfs_validate_route(unsigned int pin, enum mpm_hsfs_domain domain,
				    unsigned int hwirq, unsigned int trigger)
{
	const struct mpm_hsfs_route *route;

	if (pin >= MPM_PINS || !mpm_hsfs_routes[pin].domain)
		return -ENOENT;
	route = &mpm_hsfs_routes[pin];
	if (route->domain != domain || route->hwirq != hwirq)
		return -EXDEV;
	if (route->trigger != trigger)
		return -ERANGE;
	return 0;
}

#endif
