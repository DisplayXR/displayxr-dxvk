// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Flat-picture detector for stereo pairs: do the two eyes show one flat
 *         picture (identical, or identical up to a single horizontal shift)?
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
 *  2. The MEASURE (dxr_flat_measure): the mean absolute difference between the
 *     left eye and the right eye shifted by s cells (linear interpolation for
 *     fractional s; only the overlap counts), searched over whole cells up to
 *     1/5 of the eye's width and then refined in 1/8 cells around the best.
 *     Flat = nearly identical unshifted, or a shift that explains the whole
 *     difference: best < residual_max AND best < residual_ratio * unshifted.
 *     Measured: a flat menu at a fixed depth leaves about 1.1 after the best
 *     shift (sampling noise); real stereo stays far above 3. The ratio guards
 *     low-contrast 3D scenes, where everything is small.
 *
 *     "Nearly identical" is relative to the picture, not only an absolute
 *     number: the SIGNAL is the left eye's difference from itself moved by one
 *     cell, which is what one cell of disparity over the whole picture would
 *     measure. Identical eyes differ by less than unshifted_signal_ratio of
 *     it (and by less than unshifted_max). A dark picture has a small
 *     difference whatever its depth: a title screen of stars and a logo on
 *     black measured 2.9 to 3.1 unshifted with a signal of 2.5 to 2.7 (a
 *     ratio of 1.1 to 1.2) and 2.1 to 2.3 after the best shift, real depth
 *     that an absolute 3.0 alone called flat on every other probe.
 *
 *     The verdict has three values. Flat (1) and depth (0) are separated by a
 *     dead band: every limit is widened by the factor `band` before a probe
 *     counts as depth. In between, and when the signal is below min_signal
 *     (a black or uniform picture, or one without horizontal structure, on
 *     which no disparity could show), the probe is UNDECIDED (-1).
 *  3. The HYSTERESIS (dxr_flat_update): 2D after enter_probes consecutive flat
 *     probes (about half a second at ten probes a second), 3D again on the
 *     leave_probes-th consecutive probe that sees depth, so a scene cut never
 *     flickers the lens. An undecided probe ends both runs and holds the
 *     state the display is in, so a measure that hovers at a limit cannot
 *     switch the display back and forth.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define DXR_FLAT_GRID_X 256u //!< cells per eye, horizontally
#define DXR_FLAT_GRID_Y 24u  //!< cells per eye, vertically
#define DXR_FLAT_CELLS (DXR_FLAT_GRID_X * DXR_FLAT_GRID_Y)
#define DXR_FLAT_SAMPLES_X 8u  //!< point samples per cell, horizontally
#define DXR_FLAT_SAMPLES_Y 16u //!< point samples per cell, vertically

struct dxr_flat_params
{
	double unshifted_max;  //!< eyes this close unshifted are flat outright (luma 0..255)
	double residual_max;   //!< the best shift must leave less than this ...
	double residual_ratio; //!< ... and less than this fraction of the unshifted difference
	double max_shift_frac; //!< widest shift searched, as a fraction of the eye's width
	double unshifted_signal_ratio; //!< ... and this close relative to the signal (see dxr_flat_signal)
	double min_signal;     //!< below this signal a probe decides nothing (luma 0..255)
	double band;           //!< dead band: limits times this before a probe counts as depth (>= 1)
	uint32_t enter_probes; //!< consecutive flat probes before 2D
	uint32_t leave_probes; //!< consecutive depth probes before 3D again
};

static inline struct dxr_flat_params
dxr_flat_params_default(void)
{
	struct dxr_flat_params p;
	p.unshifted_max = 3.0;
	p.residual_max = 3.0;
	p.residual_ratio = 0.3;
	p.max_shift_frac = 0.2;
	p.unshifted_signal_ratio = 0.25;
	p.min_signal = 0.1;
	p.band = 1.5;
	p.enter_probes = 5;
	p.leave_probes = 2;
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

/*!
 * How much one cell of disparity would show on this picture: the mean
 * absolute difference between @p eye and itself moved by one cell. Zero on a
 * uniform picture (all black included) and on one that only varies
 * vertically; small on a dark one.
 */
static inline double
dxr_flat_signal(const float *eye)
{
	return dxr_flat_eye_difference(eye, eye, 1.0);
}

struct dxr_flat_measurement
{
	int flat;          //!< the verdict: 1 flat, 0 depth, -1 undecided (too little signal, or in the dead band)
	double unshifted;  //!< difference at shift 0
	double best;       //!< smallest difference found
	double best_shift; //!< where (cells; right eye content sits best_shift cells left of the left eye's)
	double signal;     //!< dxr_flat_signal of the left eye
};

//! The flat rule with every limit scaled by @p k (1 = flat, band = not depth).
static inline int
dxr_flat_rule(const struct dxr_flat_measurement *m, const struct dxr_flat_params *p, double k)
{
	const int identical = m->unshifted < k * p->unshifted_max && m->unshifted < k * p->unshifted_signal_ratio * m->signal;
	const int one_shift = m->best < k * p->residual_max && m->best < k * p->residual_ratio * m->unshifted;
	return identical || one_shift;
}

//! Measure one probe: are the two eye grids one flat picture?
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
	m.signal = dxr_flat_signal(left);
	if (m.signal < p->min_signal) {
		m.flat = -1;
	} else if (dxr_flat_rule(&m, p, 1.0)) {
		m.flat = 1;
	} else {
		m.flat = dxr_flat_rule(&m, p, p->band) ? -1 : 0;
	}
	return m;
}

struct dxr_flat_state
{
	uint32_t flat_streak;  //!< consecutive flat probes
	uint32_t depth_streak; //!< consecutive probes that saw depth
	int display_2d;        //!< the state last COMMITTED (the request succeeded)
};

/*!
 * Feed one probe verdict (dxr_flat_measurement::flat; an undecided one ends
 * both runs, which holds the state). Returns the state the display should be in now:
 * 1 = 2D, 0 = 3D. When it differs from state->display_2d the caller requests
 * that mode and, once the request succeeded, records it with
 * dxr_flat_commit; a failed request is simply retried on the next probe.
 */
static inline int
dxr_flat_update(struct dxr_flat_state *s, int flat, const struct dxr_flat_params *p)
{
	s->flat_streak = flat > 0 ? s->flat_streak + 1 : 0;
	s->depth_streak = flat == 0 ? s->depth_streak + 1 : 0;
	return s->display_2d ? (s->depth_streak < p->leave_probes) : (s->flat_streak >= p->enter_probes);
}

static inline void
dxr_flat_commit(struct dxr_flat_state *s, int display_2d)
{
	s->display_2d = display_2d;
}
