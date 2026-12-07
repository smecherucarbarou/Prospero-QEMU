/*
 * Fixed-function tessellator for the Prospero software GPU backend.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_TESS_H
#define PROSPERO_GPU_TESS_H

/* VGT_TF_PARAM.TYPE */
#define PROSPERO_TESS_ISOLINE   0u
#define PROSPERO_TESS_TRIANGLE  1u
#define PROSPERO_TESS_QUAD      2u

/* VGT_TF_PARAM.PARTITIONING */
#define PROSPERO_TESS_INTEGER   0u
#define PROSPERO_TESS_POW2      1u

/*
 * Subdivide one patch into triangles of the (u, v) domain, three entries of
 * `uv` per triangle, counter-clockwise in (u, v) unless `clockwise`.
 *
 * Integer and power-of-two partitioning of triangle and quad domains only.
 * Ring placement follows the Vulkan specification; the choice of diagonals
 * between rings has not been compared with hardware.
 *
 * Returns the number of entries written, 0 when the factors discard the patch,
 * or -1 if the mode is unsupported or `max` is too small.
 */
int prospero_tessellate(uint32_t domain, uint32_t partitioning,
                        const float outer[4], const float inner[2],
                        bool clockwise, float (*uv)[2], uint32_t max);

#endif
