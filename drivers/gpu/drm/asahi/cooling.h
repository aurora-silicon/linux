/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _ASAHI_COOLING_H
#define _ASAHI_COOLING_H

#include <linux/types.h>

#define ASAHI_LEGACY_COOLING_MAX_PSTATES	16U
#define ASAHI_LEGACY_COOLING_IDLE_NS		250000000ULL
#define ASAHI_LEGACY_COOLING_SAMPLE_SLOTS	32U

struct device;
struct asahi_legacy_cooling;

struct asahi_legacy_cooling_sample_slot {
	const void *owner;
	u32 load;
	u32 seq;
};

struct asahi_legacy_cooling_samples {
	struct asahi_legacy_cooling_sample_slot slots[ASAHI_LEGACY_COOLING_SAMPLE_SLOTS];
	u32 next_seq;
};

static inline void
asahi_legacy_cooling_sample_record(struct asahi_legacy_cooling_samples *samples,
				   const void *owner, u32 load)
{
	u32 i, victim = 0, free_idx = ASAHI_LEGACY_COOLING_SAMPLE_SLOTS;
	u32 clamped = load > 100 ? 100 : load;
	u32 seq = ++samples->next_seq;

	if (!owner)
		return;
	for (i = 0; i < ASAHI_LEGACY_COOLING_SAMPLE_SLOTS; i++) {
		if (samples->slots[i].owner == owner) {
			samples->slots[i].load = clamped;
			samples->slots[i].seq = seq;
			return;
		}
		if (!samples->slots[i].owner) {
			if (free_idx == ASAHI_LEGACY_COOLING_SAMPLE_SLOTS)
				free_idx = i;
		} else if (samples->slots[victim].owner &&
			   (s32)(samples->slots[i].seq -
				 samples->slots[victim].seq) < 0) {
			victim = i;
		}
	}
	i = free_idx < ASAHI_LEGACY_COOLING_SAMPLE_SLOTS ? free_idx : victim;
	samples->slots[i].owner = owner;
	samples->slots[i].load = clamped;
	samples->slots[i].seq = seq;
}

static inline bool
asahi_legacy_cooling_sample_take(struct asahi_legacy_cooling_samples *samples,
				 const void *owner, u32 *load)
{
	u32 i;

	if (!owner)
		return false;
	for (i = 0; i < ASAHI_LEGACY_COOLING_SAMPLE_SLOTS; i++) {
		if (samples->slots[i].owner == owner) {
			*load = samples->slots[i].load;
			samples->slots[i].owner = NULL;
			return true;
		}
	}
	return false;
}

static inline u32 asahi_legacy_cooling_max_state(u32 base_pstate,
						 u32 top_pstate)
{
	if (base_pstate < 1 || top_pstate <= base_pstate)
		return 0;
	return top_pstate - base_pstate;
}

static inline u32 asahi_legacy_cooling_pstate(u32 base_pstate, u32 top_pstate,
					      unsigned long state)
{
	u32 max_state = asahi_legacy_cooling_max_state(base_pstate, top_pstate);

	if (!max_state)
		return base_pstate ? base_pstate : 1;
	if (state >= max_state)
		return base_pstate;
	return top_pstate - (u32)state;
}

static inline bool asahi_legacy_cooling_table_valid(const u32 *power_mw,
						    u32 base_pstate,
						    u32 top_pstate)
{
	u32 s;

	if (!power_mw || base_pstate < 1 || top_pstate <= base_pstate ||
	    top_pstate >= ASAHI_LEGACY_COOLING_MAX_PSTATES)
		return false;
	for (s = base_pstate; s <= top_pstate; s++) {
		if (!power_mw[s])
			return false;
		if (s > base_pstate && power_mw[s] < power_mw[s - 1])
			return false;
	}
	return true;
}

static inline u32 asahi_legacy_cooling_effective_load(bool active, u32 util_pct,
						      u64 last_active_ns,
						      u64 now_ns)
{
	if (!active) {
		if (!last_active_ns ||
		    (now_ns > last_active_ns &&
		     now_ns - last_active_ns >= ASAHI_LEGACY_COOLING_IDLE_NS))
			return 0;
	}
	return util_pct > 100 ? 100 : util_pct;
}

static inline u32 asahi_legacy_cooling_requested_mw(const u32 *power_mw,
						    u32 base_pstate,
						    u32 top_pstate,
						    u32 cur_pstate,
						    u32 load_pct)
{
	u64 scaled;

	if (!asahi_legacy_cooling_table_valid(power_mw, base_pstate,
					      top_pstate))
		return 0;
	if (cur_pstate < base_pstate)
		cur_pstate = base_pstate;
	else if (cur_pstate > top_pstate)
		cur_pstate = top_pstate;
	if (load_pct > 100)
		load_pct = 100;
	scaled = (u64)power_mw[cur_pstate] * load_pct + 50ULL;
	return (u32)(scaled / 100ULL);
}

static inline unsigned long
asahi_legacy_cooling_power_to_state(const u32 *power_mw, u32 base_pstate,
				    u32 top_pstate, u32 granted_mw,
				    u32 last_load)
{
	u32 max_state = asahi_legacy_cooling_max_state(base_pstate, top_pstate);
	u32 load = last_load ? (last_load > 100 ? 100 : last_load) : 1;
	u64 norm = ((u64)granted_mw * 100ULL) / load;
	unsigned long state;

	if (!asahi_legacy_cooling_table_valid(power_mw, base_pstate,
					      top_pstate))
		return 0;
	for (state = 0; state < max_state; state++) {
		u32 pstate = asahi_legacy_cooling_pstate(base_pstate,
							 top_pstate, state);

		if ((u64)power_mw[pstate] <= norm)
			return state;
	}
	return max_state;
}

struct asahi_legacy_cooling *
asahi_legacy_cooling_create(struct device *dev, u32 base_pstate, u32 top_pstate,
			    const u32 *power_mw, u32 nr_pstates);
int asahi_legacy_cooling_register(struct asahi_legacy_cooling *cooling);
void asahi_legacy_cooling_unregister(struct asahi_legacy_cooling *cooling);
void asahi_legacy_cooling_free(struct asahi_legacy_cooling *cooling);
u32 asahi_legacy_cooling_ceiling(const struct asahi_legacy_cooling *cooling);
void asahi_legacy_cooling_set_active(struct asahi_legacy_cooling *cooling,
				     bool active);
void asahi_legacy_cooling_set_pstate(struct asahi_legacy_cooling *cooling,
				     u32 pstate);
void asahi_legacy_cooling_set_util(struct asahi_legacy_cooling *cooling,
				   u32 util_pct);
void asahi_legacy_cooling_clear_load(struct asahi_legacy_cooling *cooling);

#endif /* _ASAHI_COOLING_H */
