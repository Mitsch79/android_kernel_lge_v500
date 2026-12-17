/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AWIFI BL-T10 tables and integer model from LG's PM8921 BMS and the
 * batterydata library in V500 V20f/V30b. Included after v500-battery-data.h.
 * The PM8921 counter counts discharge; public cell current counts charge.
 */
#ifndef V500_STOCK_BMS_H
#define V500_STOCK_BMS_H

#define V500_BMS_CUTOFF_UV 3400000
#define V500_BMS_RCONN_MOHM 18
#define V500_BMS_RBATT_MOHM 102
#define V500_BMS_FCC_RECORDS 5
#define V500_BMS_LOAD_SAMPLES 16
#define V500_BMS_UNSET (-1)

static const int v500_bms_temp_c[] = { -20, 0, 25, 40, 60 };
static const int v500_bms_fcc_mah[] = { 4635, 4639, 4636, 4625, 4586 };
static const int v500_bms_rbatt_sf[][5] = {
	{ 1115, 209, 100, 91, 92 }, { 1115, 209, 100, 91, 92 },
	{ 1133, 216, 101, 92, 92 }, { 1178, 222, 103, 94, 94 },
	{ 1088, 240, 106, 95, 95 }, { 1106, 250, 110, 98, 96 },
	{ 1110, 248, 113, 100, 97 }, { 1121, 247, 120, 103, 99 },
	{ 1147, 229, 127, 109, 103 }, { 1186, 223, 105, 95, 94 },
	{ 1235, 226, 103, 94, 94 }, { 1290, 232, 106, 96, 95 },
	{ 1353, 241, 107, 97, 96 }, { 1432, 256, 108, 99, 97 },
	{ 1520, 280, 110, 96, 94 }, { 1610, 309, 111, 96, 94 },
	{ 1709, 345, 112, 97, 95 }, { 1788, 377, 115, 98, 94 },
	{ 1848, 414, 117, 99, 96 }, { 1842, 442, 121, 100, 96 },
	{ 1855, 459, 124, 102, 96 }, { 1894, 480, 126, 102, 98 },
	{ 1941, 505, 130, 102, 98 }, { 1997, 527, 130, 102, 97 },
	{ 2060, 544, 128, 102, 97 }, { 2140, 562, 131, 103, 98 },
	{ 2321, 593, 134, 104, 99 }, { 2769, 635, 141, 108, 101 },
	{ 3503, 693, 150, 115, 105 }, { 4852, 784, 176, 140, 123 },
};

struct v500_bms_fcc_record {
	int real_uah, real_temp_dc, cycles;
	int working_uah, working_temp_dc;
};

struct v500_stock_bms {
	bool initialized, report_down_step, charging, full_anchor;
	bool after_resume, recalc_on_resume, charge_cc_epoch_valid;
	bool low_voltage, warm_pon_pending;
	unsigned int load_index, load_count, fcc_updates, low_reports, logo_low;
	int load_ma[V500_BMS_LOAD_SAMPLES];
	int fcc_adjusted_mah[ARRAY_SIZE(v500_bms_fcc_mah)];
	struct v500_bms_fcc_record records[V500_BMS_FCC_RECORDS];
	int shutdown_iavg_ma, iavg_ua, uuc_iavg_ma, uuc_pc;
	int learned_mah, learned_temp_dc, charge_cycles, cycle_increase;
	int ocv_uv, ocv_temp_dc, last_ocv_code, last_soc_est;
	int calculated_soc, reported_soc, persist_soc, display_soc, suspend_soc;
	int fcc_uah, uuc_uah, remaining_uah, rbatt_mohm;
	int start_soc, start_real_soc, start_ocv_pc;
	int soc_at_cv, current_at_cv_ua, prev_cv_uv, prev_cv_soc;
	s64 start_cc_uah, last_cc_uah;
	s64 sample_s, report_us, charge_time_us, catch_up_time_us;
};

struct v500_bms_sample {
	s64 cc_discharge_uah, boot_s, monotonic_us;
	int ocv_uv, ocv_code, temp_dc, cell_uv, cell_ua;
	bool vi_valid, batfet, charge_active, charger_boot;
};

static int v500_bms_lerp(int y0, int x0, int y1, int x1, int x)
{
	if (y0 == y1 || x == x0)
		return y0;
	if (x0 == x1 || x == x1)
		return y1;
	return y0 + div_s64((s64)(y1 - y0) * (x - x0), x1 - x0);
}

static int v500_bms_temp_index(int temp)
{
	int col = 0;

	while (col < ARRAY_SIZE(v500_bms_temp_c) - 1 &&
	       temp > v500_bms_temp_c[col])
		col++;
	return col;
}

static int v500_bms_temp_value(const int *values, int temp)
{
	int col = v500_bms_temp_index(temp);

	if (!col || temp >= v500_bms_temp_c[col])
		return values[col];
	return v500_bms_lerp(values[col - 1], v500_bms_temp_c[col - 1],
			     values[col], v500_bms_temp_c[col], temp);
}

static int v500_bms_temp_fcc(int temp_dc)
{
	return v500_bms_temp_value(v500_bms_fcc_mah, temp_dc / 10);
}

static void v500_bms_refresh_fcc(struct v500_stock_bms *m)
{
	int i, nominal_mah;

	if (m->learned_mah <= 0)
		return;
	nominal_mah = v500_bms_temp_fcc(m->learned_temp_dc);
	for (i = 0; i < ARRAY_SIZE(v500_bms_fcc_mah); i++) {
		int ratio = v500_bms_fcc_mah[i] * 1000 / nominal_mah;

		m->fcc_adjusted_mah[i] = ratio * m->learned_mah / 1000;
	}
}

static int v500_bms_fcc(const struct v500_stock_bms *m, int temp_dc)
{
	const int *values = m->learned_mah > 0 ?
		m->fcc_adjusted_mah : v500_bms_fcc_mah;

	/* AWIFI's FCC scale-factor table contains one fixed 100% entry. */
	return v500_bms_temp_value(values, temp_dc / 10) * 1000;
}

static int v500_bms_soc_row(int soc, int rows)
{
	int row = 0;

	while (row < rows - 1 && soc < ocv_table[row].percent)
		row++;
	return row;
}

static int v500_bms_ocv_mv(int temp_dc, int soc)
{
	int temp = temp_dc / 10;
	int row = v500_bms_soc_row(soc, ARRAY_SIZE(ocv_table));
	int lower = v500_bms_temp_value(ocv_table[row].mv, temp);

	if (!row || soc <= ocv_table[row].percent)
		return lower;
	return v500_bms_lerp(v500_bms_temp_value(ocv_table[row - 1].mv, temp),
			     ocv_table[row - 1].percent,
			     lower, ocv_table[row].percent, soc);
}

static int v500_bms_column_pc(int col, int mv, bool exact_temp)
{
	int i;

	for (i = 1; i < ARRAY_SIZE(ocv_table); i++) {
		if (mv >= ocv_table[i - 1].mv[col])
			return ocv_table[i - 1].percent;
		if (mv == ocv_table[i].mv[col])
			return ocv_table[i].percent;
		if (mv > ocv_table[i].mv[col]) {
			/* The binary uses different endpoint order in its
			 * exact-column and bracketing-column branches.
			 */
			int start = exact_temp ? i : i - 1;
			int end = exact_temp ? i - 1 : i;

			return v500_bms_lerp(ocv_table[start].percent,
					     ocv_table[start].mv[col],
					     ocv_table[end].percent,
					     ocv_table[end].mv[col], mv);
		}
	}
	return 0;
}

static int v500_bms_pc_at(int temp, int mv)
{
	int col = v500_bms_temp_index(temp);
	int low, high;

	if (!col || temp >= v500_bms_temp_c[col])
		return v500_bms_column_pc(col, mv, true);
	if (mv >= ocv_table[0].mv[col])
		return 100;
	if (mv <= ocv_table[ARRAY_SIZE(ocv_table) - 1].mv[col - 1])
		return 0;
	low = v500_bms_column_pc(col - 1, mv, false);
	high = v500_bms_column_pc(col, mv, false);
	if (low && high)
		return v500_bms_lerp(low, v500_bms_temp_c[col - 1],
				     high, v500_bms_temp_c[col], temp);
	return high ?: low ?: 100;
}

static int v500_bms_pc(int temp_dc, int ocv_uv)
{
	return v500_bms_pc_at(temp_dc / 10, ocv_uv / 1000);
}

static int v500_bms_rbatt(int temp_dc, int soc)
{
	int temp = temp_dc / 10;
	int row = v500_bms_soc_row(soc, ARRAY_SIZE(v500_bms_rbatt_sf));
	int sf = v500_bms_temp_value(v500_bms_rbatt_sf[row], temp);

	if (row && soc > ocv_table[row].percent)
		sf = v500_bms_lerp(v500_bms_temp_value(v500_bms_rbatt_sf[row - 1], temp),
				  ocv_table[row - 1].percent,
				  sf, ocv_table[row].percent, soc);
	return V500_BMS_RBATT_MOHM * sf / 100 + V500_BMS_RCONN_MOHM;
}

static int v500_bms_terminal_pc(int temp_dc, int load_ma)
{
	int soc, rbatt = 0, delta_uv = 0, prev_rbatt = 0, prev_delta_uv = 0;

	for (soc = 0; soc <= 100; soc++) {
		rbatt = v500_bms_rbatt(temp_dc, soc);
		delta_uv = v500_bms_ocv_mv(temp_dc, soc) * 1000 -
			(V500_BMS_CUTOFF_UV + rbatt * load_ma);
		if (delta_uv > 0)
			break;
		prev_rbatt = rbatt;
		prev_delta_uv = delta_uv;
	}
	rbatt = v500_bms_lerp(rbatt, delta_uv, prev_rbatt, prev_delta_uv, 0);
	return v500_bms_pc(temp_dc, V500_BMS_CUTOFF_UV + rbatt * load_ma);
}

static int v500_bms_load(struct v500_stock_bms *m,
			 const struct v500_bms_sample *s, int elapsed_s)
{
	int i, total_ma = 0;

	if (!m->load_count) {
		m->iavg_ua = -s->cell_ua;
		if (m->shutdown_iavg_ma) {
			for (i = 0; i < ARRAY_SIZE(m->load_ma); i++)
				m->load_ma[i] = m->shutdown_iavg_ma;
			m->load_count = ARRAY_SIZE(m->load_ma);
		}
	} else if (elapsed_s >= 15) {
		m->iavg_ua = div_s64((s->cc_discharge_uah - m->last_cc_uah) * 3600,
				     elapsed_s);
	}
	m->last_cc_uah = s->cc_discharge_uah;
	m->load_ma[m->load_index] = max(m->iavg_ua / 1000, 250);
	m->load_index = (m->load_index + 1) % ARRAY_SIZE(m->load_ma);
	if (m->load_count < ARRAY_SIZE(m->load_ma))
		m->load_count++;
	for (i = 0; i < m->load_count; i++)
		total_ma += m->load_ma[i];
	return DIV_ROUND_CLOSEST(total_ma, m->load_count);
}

static int v500_bms_unusable(struct v500_stock_bms *m,
			     const struct v500_bms_sample *s, int elapsed_s)
{
	int load_ma = v500_bms_load(m, s, elapsed_s);
	int target_pc = v500_bms_terminal_pc(s->temp_dc, load_ma);
	int step = max(elapsed_s / 60, 1);

	if (m->uuc_pc >= 0 && abs(m->uuc_pc - target_pc) > step) {
		int uv;

		target_pc = m->uuc_pc + (target_pc > m->uuc_pc ? step : -step);
		uv = max(v500_bms_ocv_mv(s->temp_dc, target_pc) * 1000,
			 V500_BMS_CUTOFF_UV);
		load_ma = max((uv - V500_BMS_CUTOFF_UV) / m->rbatt_mohm, 1);
	}
	m->uuc_pc = target_pc;
	m->uuc_iavg_ma = load_ma;
	return m->fcc_uah * target_pc / 100;
}

static int v500_bms_rc(const struct v500_stock_bms *m)
{
	int pc = v500_bms_pc(m->ocv_temp_dc, m->ocv_uv);

	return m->fcc_uah * pc / 100;
}

static int v500_bms_usable_soc(const struct v500_stock_bms *m,
			       s64 remaining_uah, bool nearest)
{
	int usable_fcc_uah = m->fcc_uah - m->uuc_uah;
	s64 numerator = (remaining_uah - m->uuc_uah) * 100;

	if (usable_fcc_uah <= 0)
		return 0;
	if (nearest)
		numerator += numerator >= 0 ? usable_fcc_uah / 2 : -usable_fcc_uah / 2;
	return div_s64(numerator, usable_fcc_uah);
}

static int v500_bms_ocv_for_soc(const struct v500_stock_bms *m,
				const struct v500_bms_sample *s, int soc)
{
	int rc = (m->fcc_uah - m->uuc_uah) * soc / 100 +
		 m->uuc_uah + s->cc_discharge_uah;
	int pc = clamp(DIV_ROUND_CLOSEST(rc * 100, m->fcc_uah), 0, 100);
	int mv = v500_bms_ocv_mv(s->temp_dc, pc);
	int new_pc = v500_bms_pc(s->temp_dc, mv * 1000);
	int step = 5, count;

	for (count = 0; count <= 4320 - 3400 + 1 && new_pc != pc; count++) {
		int old_mv = mv;
		int old_pc = new_pc;

		mv += new_pc > pc ? -step : step;
		new_pc = v500_bms_pc(s->temp_dc, mv * 1000);
		if ((new_pc > pc && old_pc < pc) || (new_pc < pc && old_pc > pc)) {
			if (step == 5) {
				step = 1;
			} else {
				if (abs(new_pc - pc) > abs(old_pc - pc))
					mv = old_mv;
				break;
			}
		}
	}
	return mv * 1000;
}

static int v500_bms_cv(struct v500_stock_bms *m,
		       const struct v500_bms_sample *s, int soc)
{
	int terminal_uv = s->cell_uv - div_s64((s64)s->cell_ua *
					      V500_BMS_RCONN_MOHM, 1000);
	int cv_soc;

	if (m->soc_at_cv < 0) {
		if (terminal_uv >= 4320000) {
			m->soc_at_cv = soc;
			m->prev_cv_soc = soc;
			m->current_at_cv_ua = s->cell_ua;
		}
		m->prev_cv_uv = terminal_uv;
		return soc;
	}

	if (terminal_uv >= m->prev_cv_uv) {
		cv_soc = v500_bms_lerp(m->soc_at_cv, m->current_at_cv_ua,
				      100, 200000, s->cell_ua);
		cv_soc = clamp(cv_soc, 0, 100);
		if (cv_soc > m->prev_cv_soc) {
			m->prev_cv_soc = cv_soc;
			m->ocv_uv = v500_bms_ocv_for_soc(m, s, cv_soc);
		}
	}
	m->prev_cv_uv = terminal_uv;
	return m->prev_cv_soc;
}

static int v500_bms_adjust_soc(struct v500_stock_bms *m,
			      const struct v500_bms_sample *s, int soc)
{
	int ocv_est_uv, soc_est, n, pc, pc_new, mv, delta_uv, limit_uv;

	if (!s->vi_valid || m->fcc_uah <= m->uuc_uah)
		return soc;
	if (s->cell_ua > 0 && s->batfet)
		return v500_bms_cv(m, s, soc);
	ocv_est_uv = s->cell_uv - div_s64((s64)s->cell_ua * m->rbatt_mohm, 1000);
	pc = v500_bms_pc(s->temp_dc, ocv_est_uv);
	soc_est = v500_bms_usable_soc(m, m->fcc_uah * pc / 100, false);
	soc_est = clamp(soc_est, 0, 100);
	if (soc_est == soc || soc_est > 15 || soc >= 90)
		return soc;
	n = clamp(soc + soc_est + (m->last_soc_est < 0 ? soc : m->last_soc_est),
		  1, 200);
	m->last_soc_est = soc_est;
	pc = v500_bms_pc(m->ocv_temp_dc, m->ocv_uv);
	if (pc > 0) {
		mv = 1;
		pc_new = v500_bms_pc(m->ocv_temp_dc, m->ocv_uv - mv * 1000);
		while (pc_new == pc) {
			mv += 10;
			pc_new = v500_bms_pc(m->ocv_temp_dc, m->ocv_uv - mv * 1000);
		}
	} else {
		pc = 1;
		pc_new = 0;
		mv = 1;
	}
	delta_uv = div_s64((s64)(soc - soc_est) * mv * 1000, n * (pc - pc_new));
	limit_uv = DIV_ROUND_CLOSEST(abs(s->cell_ua), 1000);
	if (!m->low_voltage)
		limit_uv = min(limit_uv, m->ocv_uv > 3800000 ? 50 : 100);
	m->ocv_uv = min(m->ocv_uv - clamp(delta_uv, -limit_uv, limit_uv), 4320000);
	soc = clamp(v500_bms_usable_soc(m, v500_bms_rc(m) -
				       s->cc_discharge_uah, false), 0, 100);
	return soc == 0 && soc_est >= 3 ? 1 : soc;
}

static int v500_bms_scaled_soc(int soc, bool charger_boot)
{
	return min(100, max(soc, 0) * (charger_boot ? 103 : 104) / 101);
}

static void v500_bms_charge_start(struct v500_stock_bms *m,
				 const struct v500_bms_sample *s)
{
	m->charging = true;
	m->start_soc = v500_bms_scaled_soc(m->reported_soc, s->charger_boot);
	m->start_real_soc = div_s64((v500_bms_rc(m) - s->cc_discharge_uah) * 100,
				     m->fcc_uah);
	/* Legacy charging_began passes deci-degrees directly to interpolate_pc. */
	m->start_ocv_pc = v500_bms_pc_at(s->temp_dc, m->ocv_uv / 1000);
	m->charge_cc_epoch_valid = true;
	m->start_cc_uah = s->cc_discharge_uah;
	m->charge_time_us = 0;
	m->catch_up_time_us = 0;
	m->soc_at_cv = V500_BMS_UNSET;
}

static void v500_bms_record_fcc(struct v500_stock_bms *m, int new_uah, int temp_dc)
{
	struct v500_bms_fcc_record *record;
	int i, average = 0, adjusted = 0, tolerance;
	int nominal_mah = v500_bms_temp_fcc(temp_dc);

	record = &m->records[m->fcc_updates % ARRAY_SIZE(m->records)];
	*record = (struct v500_bms_fcc_record) {
		.real_uah = new_uah, .real_temp_dc = temp_dc,
		.working_uah = new_uah, .working_temp_dc = temp_dc,
		.cycles = m->charge_cycles,
	};
	m->fcc_updates++;
	if (m->fcc_updates < ARRAY_SIZE(m->records))
		return;

	for (i = 0; i < ARRAY_SIZE(m->records); i++)
		if (m->records[i].cycles + 50 < m->charge_cycles)
			return;

	for (i = 0; i < ARRAY_SIZE(m->records); i++) {
		int old_mah;

		record = &m->records[i];
		if (record->working_temp_dc != temp_dc) {
			old_mah = v500_bms_temp_fcc(record->working_temp_dc);
			/* Preserve the Stock integer division before multiplication. */
			record->working_uah = record->working_uah / old_mah * nominal_mah;
			record->working_temp_dc = temp_dc;
		}
		average += record->working_uah;
	}
	average /= ARRAY_SIZE(m->records);
	tolerance = average * 5 / 100;
	for (i = 0; i < ARRAY_SIZE(m->records); i++) {
		record = &m->records[i];
		if (abs(record->working_uah - average) > tolerance)
			record->working_uah = average;
		adjusted += record->working_uah;
	}
	m->learned_mah = adjusted / ARRAY_SIZE(m->records) / 1000;
	m->learned_temp_dc = temp_dc;
	v500_bms_refresh_fcc(m);
}

static void v500_bms_charge_end(struct v500_stock_bms *m,
				const struct v500_bms_sample *s, bool full)
{
	int fcc_uah, delta_soc, end_soc;
	s64 delta_cc, new_uah;

	if (!m->charging)
		return;
	if (full && m->start_soc <= 20 && m->start_ocv_pc <= 30 &&
	    m->charge_cc_epoch_valid) {
		delta_soc = 100 - m->start_real_soc;
		delta_cc = m->start_cc_uah - s->cc_discharge_uah;
		fcc_uah = v500_bms_fcc(m, s->temp_dc);
		/* Do not learn across a changed/reset hardware CC reference. */
		if (delta_soc > 0 && delta_cc > 0) {
			new_uah = div_s64(delta_cc * 100, delta_soc);
			if (new_uah >= fcc_uah / 2 && new_uah * 100 <= (s64)fcc_uah * 105)
				v500_bms_record_fcc(m, new_uah, s->temp_dc);
		}
	}
	end_soc = full ? 100 : m->calculated_soc;
	if (end_soc > m->start_soc) {
		m->cycle_increase += end_soc - m->start_soc;
		if (m->cycle_increase > 100) {
			m->charge_cycles++;
			m->cycle_increase %= 100;
		}
	}
	m->charging = false;
	m->soc_at_cv = V500_BMS_UNSET;
	m->charge_time_us = 0;
	m->catch_up_time_us = 0;
}

static bool v500_bms_low_voltage(const struct v500_stock_bms *m, int uv)
{
	return uv <= V500_BMS_CUTOFF_UV + (m->low_voltage ? 70000 : 20000);
}

static bool v500_bms_sample_due(const struct v500_stock_bms *m, int uv, s64 now_s)
{
	int period_s = v500_bms_low_voltage(m, uv) ? 1 : 20;

	return !m->initialized || m->warm_pon_pending || now_s - m->sample_s >= period_s;
}

static bool v500_bms_calculate(struct v500_stock_bms *m,
			       const struct v500_bms_sample *s,
			       int shutdown_soc, int sbl_uv)
{
	bool first = !m->initialized;
	bool new_ocv = !first && m->last_ocv_code != s->ocv_code;
	int elapsed_s = first ? 0 : min_t(s64, INT_MAX, s->boot_s - m->sample_s);
	int soc, soc_rbatt;

	if (!new_ocv && !v500_bms_sample_due(m, s->cell_uv, s->boot_s))
		return false;
	if (s->vi_valid)
		m->low_voltage = v500_bms_low_voltage(m, s->cell_uv);
	if (first || new_ocv) {
		m->ocv_uv = s->ocv_uv;
		m->ocv_temp_dc = s->temp_dc;
		m->last_ocv_code = s->ocv_code;
		m->last_cc_uah = 0;
		m->full_anchor = false;
		m->charge_cc_epoch_valid = false;
	}
	if (first) {
		m->uuc_pc = V500_BMS_UNSET;
		m->last_soc_est = V500_BMS_UNSET;
		m->soc_at_cv = V500_BMS_UNSET;
		m->reported_soc = V500_BMS_UNSET;
		m->logo_low = sbl_uv > 3400000 ? 0 : 1;
	}
	m->sample_s = s->boot_s;
	m->fcc_uah = v500_bms_fcc(m, s->temp_dc);
	m->remaining_uah = v500_bms_rc(m) - s->cc_discharge_uah;
	soc_rbatt = div_s64((s64)m->remaining_uah * 100, m->fcc_uah);
	m->rbatt_mohm = v500_bms_rbatt(s->temp_dc, soc_rbatt);
	m->uuc_uah = v500_bms_unusable(m, s, elapsed_s);
	soc = v500_bms_usable_soc(m, m->remaining_uah, true);
	if (first && soc < 0) {
		m->ocv_uv = v500_bms_ocv_for_soc(m, s, 0);
		soc = 0;
	}
	soc = clamp(soc, 0, 100);
	if (first && shutdown_soc >= 0 && soc != shutdown_soc &&
	    abs(soc - shutdown_soc) <= 25 && (soc || sbl_uv >= 3500000)) {
		m->ocv_uv = v500_bms_ocv_for_soc(m, s, shutdown_soc);
		soc = shutdown_soc;
	}
	m->calculated_soc = v500_bms_adjust_soc(m, s, soc);
	m->remaining_uah = v500_bms_rc(m) - s->cc_discharge_uah;
	m->initialized = true;
	return true;
}

static bool v500_bms_report(struct v500_stock_bms *m, s64 now_us)
{
	int soc = m->calculated_soc, last_soc = m->reported_soc;
	s64 elapsed_us = m->report_us ? now_us - m->report_us : 0;

	if (elapsed_us > 0 && elapsed_us < 100000 && last_soc >= 0)
		return false;
	if (m->charging) {
		if (!m->charge_time_us)
			m->catch_up_time_us = clamp_t(s64,
				(s64)(soc - last_soc) * 60000000, 0, 600000000);
		m->charge_time_us = min_t(s64, m->charge_time_us + elapsed_us, 600000000);
		if (soc == last_soc)
			m->catch_up_time_us = 0;
	}
	if (last_soc >= 0 && soc > last_soc && soc != 100) {
		if (!m->charging) {
			soc = last_soc;
		} else if (m->catch_up_time_us > m->charge_time_us) {
			int catch_up_s = DIV_ROUND_UP((int)m->catch_up_time_us, 1000000);
			int charge_s = DIV_ROUND_UP((int)m->charge_time_us, 1000000);

			soc = ((catch_up_s - charge_s) * last_soc +
			       charge_s * soc) / catch_up_s;
		}
	}
	if (last_soc >= 0 && m->after_resume) {
		if (!m->recalc_on_resume || soc > m->suspend_soc)
			soc = m->suspend_soc;
		m->after_resume = false;
	} else if (last_soc >= 0 && soc < last_soc && soc) {
		m->report_down_step = !m->report_down_step;
		soc = last_soc - m->report_down_step;
	} else if (last_soc >= 0 && soc > last_soc && soc != 100) {
		soc = last_soc + 1;
	}
	m->reported_soc = clamp(soc, 0, 100);
	m->persist_soc = m->reported_soc;
	m->report_us = now_us;
	return m->reported_soc != last_soc;
}

static int v500_bms_display_soc(struct v500_stock_bms *m, int uv, bool charger_boot)
{
	int soc = v500_bms_scaled_soc(m->reported_soc, charger_boot);

	if (!charger_boot) {
		if (uv > 3150000) {
			m->low_reports = 0;
		} else if (uv < 3150000 && soc > 0) {
			if (m->low_reports)
				return 0;
			m->low_reports++;
		}
		return soc;
	}

	if (uv <= 3650000 && m->logo_low) {
		/*
		 * The first rising low-voltage charge arms a fresh warm PON
		 * epoch. Subsequent low reports count up to the Stock hold.
		 */
		if (m->logo_low == 1 && uv <= 3400000) {
			soc = 0;
		} else if (m->logo_low < 5) {
			soc = 0;
			if (m->logo_low == 1)
				m->warm_pon_pending = true;
			m->logo_low++;
		} else {
			soc = min(soc, 2);
		}
		m->reported_soc = soc;
	} else {
		m->logo_low = 0;
	}
	if (soc > 0 && soc <= 20)
		soc--;
	return soc;
}

#endif
