// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Flat-picture detector for stereo pairs: do the two eyes show one flat
 *         picture (identical, or identical up to a single horizontal shift),
 *         depth, or too little to tell?
 *
 * Shared by every stereo path that switches the display to 2D while the eyes
 * show a flat picture (menus, loading screens, a stereo effect switched off).
 * Self-contained: no graphics API, no allocation, C++11. The canonical copy
 * lives in DisplayXR Play (bridge/common/dxr_flat_detect.h); other trees
 * vendor it byte for byte.
 *
 * Three pieces:
 *
 *  1. The GRID. Each eye is reduced to DXR_FLAT_GRID_X x DXR_FLAT_GRID_Y cells
 *     of luma on a 0..255 scale, (2R + 5G + B) / 8 of the display-encoded
 *     colour. Fine horizontally, since the comparison searches a horizontal
 *     shift. The GPU paths reduce on the GPU and read a small result back;
 *     dxr_flat_grid_from_rgba8 is the CPU reference of the sampling (8 x 16
 *     point samples per cell, at the cell's sub-grid centres) and what the
 *     offline test runs on captures.
 *  2. The MEASURE (dxr_flat_measure). The mean absolute difference between the
 *     left eye and the right eye shifted by s cells (linear interpolation for
 *     fractional s; only the overlap counts) is searched over whole cells up
 *     to 1/5 of the eye's width and then refined in 1/8 cells around the best.
 *     What is left after the best shift (the RESIDUAL) is then judged against
 *     the picture's own detail, not against a fixed luma step:
 *
 *       - TEXTURE is the mean horizontal luma step between neighbouring cells
 *         (both eyes averaged). It is what a sub-cell misalignment costs, so
 *         residual / texture does not scale with brightness or contrast the
 *         way the residual alone does.
 *       - The grid is cut into DXR_FLAT_BLOCK_X x DXR_FLAT_BLOCK_Y cell blocks
 *         (16 x 6 of them). A block is INFORMATIVE when its texture reaches
 *         block_texture_min, and MISMATCHED when it is informative and its
 *         residual reaches block_ratio times its texture.
 *       - NORMALISED = residual / texture summed over the informative blocks.
 *
 *     Three outcomes (DXR_FLAT_VERDICT_*):
 *
 *       NONE   fewer than min_blocks informative blocks: a black, uniform or
 *              nearly uniform picture (fades, loading screens). Either answer
 *              would be a guess, so the caller keeps the state it has.
 *       DEPTH  normalised >= depth_min, or at least depth_block_frac of the
 *              informative blocks (and at least two) mismatched. The block
 *              rule catches a near object in front of a flat backdrop, which
 *              a whole-picture mean dilutes.
 *       FLAT   normalised < flat_max and at most flat_block_frac of the
 *              informative blocks mismatched: identical eyes, or one picture
 *              seated at one depth (a single shift explains everything).
 *       In between (normalised in [flat_max, depth_min), or a few mismatched
 *       blocks) the verdict is NONE: the gap is the measure's own hysteresis.
 *
 *     Why not absolute luma (the rule until now: flat when the unshifted
 *     difference < 3.0, or the residual < 3.0 and < 0.3 of the unshifted):
 *     a dark picture has small differences whatever it shows. Measured on a
 *     dark D3D11 title with an engine-drawn pair (1332010; half-size captures,
 *     luma 0..255; "old" is that rule):
 *
 *                                   luma unshifted residual normalised mismatched  old
 *       gameplay, real pair          21     3.80     3.18     1.69     51 of 68  depth
 *       start menu, 3D backdrop       8     1.09     0.88     1.40     10 of 19  FLAT (wrong)
 *       pause menu on a blurred pair 10     1.37     1.37     0.96     21 of 35  FLAT (wrong)
 *       2D frame, identical eyes     10     0.00     0.00     0.00      0 of 62  flat
 *
 *     and live the lens went 2D on 2.6 / 1.8, 2.9 / 2.2 and 1.6 / 1.5
 *     (unshifted / residual) with a real pair on screen, 3D again on 3.0 / 2.1.
 *     The same eyes made flat (one eye copied to the other and shifted by 1 to
 *     45 pixels) measure normalised 0.00 - 0.38 with no mismatched block, and
 *     the real pairs at half and at a quarter of their brightness still read
 *     depth or, once, no verdict. So flat_max = 0.5 and depth_min = 0.8 sit
 *     between the two groups (up to 0.38, and 0.96 - 1.69), each with margin.
 *     A zero-mean normalised cross-correlation of the grids was measured too
 *     and separates worse: it is carried by the large shapes, which the two
 *     eyes share whatever the depth (real pairs 0.91 - 0.96 at the best
 *     shift, flat ones 0.986 - 1.0).
 *     block_texture_min = 0.6 keeps 8-bit rounding and film grain out: a
 *     uniform picture with independent noise of 4 levels per pixel in each
 *     eye has no informative block at all (its cells step by 0.2 - 0.4).
 *  3. The HYSTERESIS (dxr_flat_update): 2D after enter_probes flat probes
 *     (about half a second at ten probes a second), 3D again on the
 *     leave_probes-th probe that sees depth. Leaving is the fast direction on
 *     purpose: a 3D picture shown in 2D loses its depth, a flat one shown in
 *     3D looks the same. A NONE probe changes nothing and breaks no streak (a
 *     fade inside a menu does not restart the count), but hold_probes of them
 *     in a row drop both streaks: after a long blank the evidence is stale.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define DXR_FLAT_GRID_X 256u //!< cells per eye, horizontally
#define DXR_FLAT_GRID_Y 24u  //!< cells per eye, vertically
#define DXR_FLAT_CELLS (DXR_FLAT_GRID_X * DXR_FLAT_GRID_Y)
#define DXR_FLAT_SAMPLES_X 8u  //!< point samples per cell, horizontally
#define DXR_FLAT_SAMPLES_Y 16u //!< point samples per cell, vertically
#define DXR_FLAT_BLOCK_X 16u   //!< cells per block, horizontally
#define DXR_FLAT_BLOCK_Y 4u    //!< cells per block, vertically
#define DXR_FLAT_BLOCKS_X (DXR_FLAT_GRID_X / DXR_FLAT_BLOCK_X)
#define DXR_FLAT_BLOCKS_Y (DXR_FLAT_GRID_Y / DXR_FLAT_BLOCK_Y)
#define DXR_FLAT_BLOCKS (DXR_FLAT_BLOCKS_X * DXR_FLAT_BLOCKS_Y)

#define DXR_FLAT_VERDICT_DEPTH 0 //!< the eyes show depth
#define DXR_FLAT_VERDICT_FLAT 1  //!< the eyes show one flat picture
#define DXR_FLAT_VERDICT_NONE 2  //!< not enough in the picture to tell: keep the current state

struct dxr_flat_params
{
	double block_texture_min; //!< a block with less texture than this says nothing (luma 0..255 per cell step)
	double block_ratio;       //!< an informative block is mismatched from this residual / texture on
	uint32_t min_blocks;      //!< fewer informative blocks than this: no verdict
	double flat_max;          //!< flat below this normalised residual ...
	double flat_block_frac;   //!< ... with at most this fraction of the informative blocks mismatched
	double depth_min;         //!< depth from this normalised residual on ...
	double depth_block_frac;  //!< ... or from this fraction of the informative blocks mismatched (two at least)
	double max_shift_frac;    //!< widest shift searched, as a fraction of the eye's width
	uint32_t enter_probes;    //!< flat probes before 2D
	uint32_t leave_probes;    //!< depth probes before 3D again
	uint32_t hold_probes;     //!< this many probes without a verdict in a row drop both streaks
};

static inline struct dxr_flat_params
dxr_flat_params_default(void)
{
	struct dxr_flat_params p;
	p.block_texture_min = 0.6;
	p.block_ratio = 1.0;
	p.min_blocks = 8;
	p.flat_max = 0.5;
	p.flat_block_frac = 0.04;
	p.depth_min = 0.8;
	p.depth_block_frac = 0.10;
	p.max_shift_frac = 0.2;
	p.enter_probes = 5;
	p.leave_probes = 2;
	p.hold_probes = 20;
	return p;
}

//! Luma on a 0..255 scale from display-encoded 8-bit channels.
static inline float
dxr_flat_luma8(uint32_t r, uint32_t g, uint32_t b)
{
	return (float)(r * 2u + g * 5u + b) / 8.0f;
}

/*!
 * CPU reference of the grid: one eye of an RGBA8 (or BGRA8) image.
 *
 * @p eye_x0 / @p eye_w select the eye's columns (side by side: 0 and w/2 for
 * the left eye, w/2 and w - w/2 for the right). Each cell averages
 * DXR_FLAT_SAMPLES_X x DXR_FLAT_SAMPLES_Y point samples per channel, the
 * average is quantised to 8 bits as an UNORM render target would, and the
 * cell's luma is taken from that. @p out holds DXR_FLAT_CELLS floats, row major.
 */
static inline void
dxr_flat_grid_from_rgba8(const uint8_t *pixels,
                         uint32_t stride,
                         uint32_t height,
                         uint32_t eye_x0,
                         uint32_t eye_w,
                         int bgra,
                         float *out)
{
	const double cw = (double)eye_w / DXR_FLAT_GRID_X;
	const double ch = (double)height / DXR_FLAT_GRID_Y;
	const uint32_t ri = bgra ? 2u : 0u, bi = bgra ? 0u : 2u;
	for (uint32_t cy = 0; cy < DXR_FLAT_GRID_Y; cy++) {
		for (uint32_t cx = 0; cx < DXR_FLAT_GRID_X; cx++) {
			uint32_t sum[3] = {0, 0, 0};
			for (uint32_t sy = 0; sy < DXR_FLAT_SAMPLES_Y; sy++) {
				uint32_t y = (uint32_t)(cy * ch + (sy + 0.5) * ch / DXR_FLAT_SAMPLES_Y);
				if (y >= height) y = height - 1;
				const uint8_t *row = pixels + (size_t)y * stride;
				for (uint32_t sx = 0; sx < DXR_FLAT_SAMPLES_X; sx++) {
					uint32_t x = (uint32_t)(cx * cw + (sx + 0.5) * cw / DXR_FLAT_SAMPLES_X);
					if (x >= eye_w) x = eye_w - 1;
					const uint8_t *p = row + (size_t)(eye_x0 + x) * 4u;
					sum[0] += p[ri];
					sum[1] += p[1];
					sum[2] += p[bi];
				}
			}
			const uint32_t n = DXR_FLAT_SAMPLES_X * DXR_FLAT_SAMPLES_Y;
			out[cy * DXR_FLAT_GRID_X + cx] =
			    dxr_flat_luma8((sum[0] + n / 2) / n, (sum[1] + n / 2) / n, (sum[2] + n / 2) / n);
		}
	}
}

/*!
 * Mean absolute luma difference between @p left and @p right shifted by
 * @p shift cells (right sampled at x - shift), linear interpolation for a
 * fractional shift. Only the overlapping part counts.
 */
static inline double
dxr_flat_eye_difference(const float *left, const float *right, double shift)
{
	double sum = 0.0;
	uint32_t count = 0;
	for (uint32_t y = 0; y < DXR_FLAT_GRID_Y; y++) {
		const float *l = left + (size_t)y * DXR_FLAT_GRID_X;
		const float *r = right + (size_t)y * DXR_FLAT_GRID_X;
		for (uint32_t x = 0; x < DXR_FLAT_GRID_X; x++) {
			const double rx = (double)x - shift;
			if (rx < 0.0 || rx > DXR_FLAT_GRID_X - 1.0) {
				continue;
			}
			const uint32_t x0 = (uint32_t)rx;
			const uint32_t x1 = x0 + 1 < DXR_FLAT_GRID_X ? x0 + 1 : x0;
			const double t = rx - x0;
			const double v = r[x0] * (1.0 - t) + r[x1] * t;
			const double d = l[x] - v;
			sum += d < 0.0 ? -d : d;
			count++;
		}
	}
	return count > 0 ? sum / count : 0.0;
}

struct dxr_flat_measurement
{
	int flat;          //!< 1 when verdict is DXR_FLAT_VERDICT_FLAT (for callers with two outcomes)
	int verdict;       //!< DXR_FLAT_VERDICT_*
	double unshifted;  //!< difference at shift 0
	double best;       //!< smallest difference found (the residual over the whole grid)
	double best_shift; //!< where (cells; right eye content sits best_shift cells left of the left eye's)
	double texture;    //!< mean horizontal cell step in the informative blocks (0 without any)
	double normalised; //!< residual / texture over the informative blocks (0 without any)
	uint32_t blocks_informative; //!< blocks with enough texture to judge
	uint32_t blocks_mismatched;  //!< of those, blocks the best shift does not explain
};

/*!
 * The block statistics of one probe at @p shift: fills texture, normalised and
 * the two block counts of @p m. A cell counts when it and its right neighbour
 * both lie in the overlap; a block counts when half of its cells do.
 */
static inline void
dxr_flat_block_stats(const float *left,
                     const float *right,
                     double shift,
                     const struct dxr_flat_params *p,
                     struct dxr_flat_measurement *m)
{
	double resid[DXR_FLAT_BLOCKS], tex[DXR_FLAT_BLOCKS];
	uint32_t count[DXR_FLAT_BLOCKS];
	for (uint32_t i = 0; i < DXR_FLAT_BLOCKS; i++) {
		resid[i] = tex[i] = 0.0;
		count[i] = 0;
	}
	for (uint32_t y = 0; y < DXR_FLAT_GRID_Y; y++) {
		const float *l = left + (size_t)y * DXR_FLAT_GRID_X;
		const float *r = right + (size_t)y * DXR_FLAT_GRID_X;
		const uint32_t brow = (y / DXR_FLAT_BLOCK_Y) * DXR_FLAT_BLOCKS_X;
		int have_prev = 0;
		double prev = 0.0; // the shifted right eye at x - 1
		for (uint32_t x = 0; x < DXR_FLAT_GRID_X; x++) {
			const double rx = (double)x - shift;
			if (rx < 0.0 || rx > DXR_FLAT_GRID_X - 1.0) {
				have_prev = 0;
				continue;
			}
			const uint32_t x0 = (uint32_t)rx;
			const uint32_t x1 = x0 + 1 < DXR_FLAT_GRID_X ? x0 + 1 : x0;
			const double t = rx - x0;
			const double v = r[x0] * (1.0 - t) + r[x1] * t;
			if (have_prev) {
				// The pair of cells (x - 1, x): residual at x - 1, step from x - 1 to x.
				const double d = (double)l[x - 1] - prev;
				const double gl = (double)l[x] - (double)l[x - 1];
				const double gr = v - prev;
				const uint32_t b = brow + (x - 1) / DXR_FLAT_BLOCK_X;
				resid[b] += d < 0.0 ? -d : d;
				tex[b] += 0.5 * ((gl < 0.0 ? -gl : gl) + (gr < 0.0 ? -gr : gr));
				count[b]++;
			}
			prev = v;
			have_prev = 1;
		}
	}
	double resid_sum = 0.0, tex_sum = 0.0;
	uint32_t cells = 0;
	m->blocks_informative = 0;
	m->blocks_mismatched = 0;
	for (uint32_t i = 0; i < DXR_FLAT_BLOCKS; i++) {
		if (count[i] < DXR_FLAT_BLOCK_X * DXR_FLAT_BLOCK_Y / 2u || tex[i] < p->block_texture_min * count[i]) {
			continue;
		}
		m->blocks_informative++;
		if (resid[i] >= p->block_ratio * tex[i]) {
			m->blocks_mismatched++;
		}
		resid_sum += resid[i];
		tex_sum += tex[i];
		cells += count[i];
	}
	m->texture = cells > 0 ? tex_sum / cells : 0.0;
	m->normalised = tex_sum > 0.0 ? resid_sum / tex_sum : 0.0;
}

//! Measure one probe: do the two eye grids show one flat picture, depth, or too little to tell?
static inline struct dxr_flat_measurement
dxr_flat_measure(const float *left, const float *right, const struct dxr_flat_params *p)
{
	struct dxr_flat_measurement m;
	const int max_shift = (int)(DXR_FLAT_GRID_X * p->max_shift_frac);
	m.unshifted = dxr_flat_eye_difference(left, right, 0.0);
	m.best = m.unshifted;
	m.best_shift = 0.0;
	// Coarse search over whole cells, then refine around the best one.
	for (int s = -max_shift; s <= max_shift; s++) {
		const double d = dxr_flat_eye_difference(left, right, (double)s);
		if (d < m.best) {
			m.best = d;
			m.best_shift = s;
		}
	}
	const double coarse = m.best_shift;
	for (double s = coarse - 1.0; s <= coarse + 1.0; s += 0.125) {
		const double d = dxr_flat_eye_difference(left, right, s);
		if (d < m.best) {
			m.best = d;
			m.best_shift = s;
		}
	}
	dxr_flat_block_stats(left, right, m.best_shift, p, &m);
	const double n = (double)m.blocks_informative;
	if (m.blocks_informative < p->min_blocks) {
		m.verdict = DXR_FLAT_VERDICT_NONE;
	} else if (m.normalised >= p->depth_min ||
	           (m.blocks_mismatched >= 2 && (double)m.blocks_mismatched >= p->depth_block_frac * n)) {
		m.verdict = DXR_FLAT_VERDICT_DEPTH;
	} else if (m.normalised < p->flat_max && (double)m.blocks_mismatched <= p->flat_block_frac * n) {
		m.verdict = DXR_FLAT_VERDICT_FLAT;
	} else {
		m.verdict = DXR_FLAT_VERDICT_NONE;
	}
	m.flat = m.verdict == DXR_FLAT_VERDICT_FLAT;
	return m;
}

struct dxr_flat_state
{
	uint32_t flat_streak;  //!< flat probes with no depth probe in between
	uint32_t depth_streak; //!< depth probes with no flat probe in between
	int display_2d;        //!< the state last COMMITTED (the request succeeded)
	uint32_t none_streak;  //!< consecutive probes without a verdict
};

/*!
 * Feed one probe verdict (DXR_FLAT_VERDICT_*; a caller with two outcomes
 * passes 1 for flat and 0 for depth, as before). Returns the state the display
 * should be in now: 1 = 2D, 0 = 3D. When it differs from state->display_2d the
 * caller requests that mode and, once the request succeeded, records it with
 * dxr_flat_commit; a failed request is simply retried on the next probe.
 * DXR_FLAT_VERDICT_NONE never asks for a change.
 */
static inline int
dxr_flat_update(struct dxr_flat_state *s, int verdict, const struct dxr_flat_params *p)
{
	if (verdict == DXR_FLAT_VERDICT_NONE) {
		if (++s->none_streak >= p->hold_probes) {
			s->flat_streak = 0;
			s->depth_streak = 0;
		}
		return s->display_2d;
	}
	const int flat = verdict == DXR_FLAT_VERDICT_FLAT;
	s->none_streak = 0;
	s->flat_streak = flat ? s->flat_streak + 1 : 0;
	s->depth_streak = flat ? 0 : s->depth_streak + 1;
	return s->display_2d ? (s->depth_streak < p->leave_probes) : (s->flat_streak >= p->enter_probes);
}

static inline void
dxr_flat_commit(struct dxr_flat_state *s, int display_2d)
{
	s->display_2d = display_2d;
}
