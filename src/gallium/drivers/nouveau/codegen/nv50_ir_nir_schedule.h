/*
 * SPDX-License-Identifier: MIT
 */

#ifndef __NV50_IR_NIR_SCHEDULE_H__
#define __NV50_IR_NIR_SCHEDULE_H__

struct nir_shader;

/* Orders the instructions for the latency of texture fetches on GK20A. Has to
 * run after nir_convert_from_ssa.
 */
bool nv50_ir_nir_schedule(struct nir_shader *);

#endif // __NV50_IR_NIR_SCHEDULE_H__
