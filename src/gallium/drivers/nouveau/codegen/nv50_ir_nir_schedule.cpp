/*
 * SPDX-License-Identifier: MIT
 */

/* The more texture fetches are in flight, the less a shader waits for memory.
 * A thread can start several of them before it uses the first result, but then
 * it needs registers for all of the results. With more than 32 registers per
 * thread, an MP can't run all of its 64 warps at once anymore, and with 256 it
 * only runs 8 of them. So this needs a compromise.
 *
 * nir_schedule() starts as much as possible as early as possible. Its limit for
 * registers doesn't help when there are many independent calculations, because
 * it has started all of them already when it gets there. When a shader needs
 * too many registers after that, try something else: keep the original order,
 * which is good for registers, and only move fetches (with everything they
 * need) up as long as the values that are live at any time fit into a given
 * number of registers. Then take the order that should be the fastest one.
 */

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_schedule.h"

#include "nv50_ir_nir_schedule.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace {

// Live scalars that a shader may have with the other order. The first one makes
// 32 warps possible, the second one is for the shaders that need more anyway.
const int pressureLimits[] = { 60, 124 };

// Rough numbers for textures that aren't in the cache. Together they lead to the
// speed that was measured for 4 fetches from a 2048x2048 texture.
const int fetchLatency = 800; // in cycles
const int maxFetches = 96; // of all warps

int
getWarps(int pressure)
{
   // Register allocation needs a few more of them, but it also can fold some
   // values into other instructions. This is where 32 registers often suffice.
   const int gprs = pressure <= 38 ? 32 : align(pressure + 2, 8);

   // see TargetNVC0::getFreeGPRs()
   return MIN2((65536 / 32 / gprs) & ~3, 64);
}

// in registers
int
getSize(const nir_def *def)
{
   const nir_instr *instr = nir_def_instr(def);

   if (instr->type == nir_instr_type_load_const ||
       instr->type == nir_instr_type_undef)
      return 0;
   if (instr->type == nir_instr_type_intrinsic) {
      const nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
      if (intrin->intrinsic == nir_intrinsic_decl_reg)
         return 0;
      // This usually becomes a part of the instruction that uses it.
      if (intrin->intrinsic == nir_intrinsic_load_ubo &&
          nir_src_is_const(intrin->src[0]) && nir_src_is_const(intrin->src[1]))
         return 0;
   }
   return def->num_components * (def->bit_size == 64 ? 2 : 1);
}

typedef std::vector<const nir_def *> DefList;

bool
addDef(nir_def *def, void *list)
{
   reinterpret_cast<DefList *>(list)->push_back(def);
   return true;
}

bool
addSrc(nir_src *src, void *list)
{
   reinterpret_cast<DefList *>(list)->push_back(src->ssa);
   return true;
}

// The number of live scalars after each instruction, as a tree, to change it for
// many instructions at once.
class Pressure
{
public:
   void init(int count)
   {
      size = util_next_power_of_two(count);
      nodes.assign(size * 2, Node { 0, 0 });
   }

   // from first to last, if there is anything between them
   void add(int first, int last, int value)
   {
      if (first <= last)
         add(1, 0, size - 1, first, last, value);
   }

   int getMax() const { return nodes[1].max; }

private:
   struct Node
   {
      int max;
      int all; // for everything below, included in max
   };

   void add(int n, int begin, int end, int first, int last, int value)
   {
      if (first <= begin && end <= last) {
         nodes[n].max += value;
         nodes[n].all += value;
         return;
      }
      const int mid = (begin + end) / 2;
      if (first <= mid)
         add(n * 2, begin, mid, first, last, value);
      if (last > mid)
         add(n * 2 + 1, mid + 1, end, first, last, value);
      nodes[n].max = MAX2(nodes[n * 2].max, nodes[n * 2 + 1].max) + nodes[n].all;
   }

   std::vector<Node> nodes;
   int size;
};

class Scheduler
{
public:
   typedef std::vector<nir_instr *> Order;

   Scheduler(nir_function_impl *);

   Order getOrder() const;
   void setOrder(const Order&);

   int getPressure() const;
   float estimateTime(int pressure) const; // per warp, lower is better

   void moveFetches(int limit);

private:
   struct Range
   {
      int first, last; // live after these instructions, none if last < first
   };
   struct Change
   {
      const nir_def *def;
      Range old;
   };

   void moveFetches(nir_block *, int limit);
   bool moveFetch(nir_instr *, int now, int limit);
   bool addToSlice(nir_instr *, int now);
   void append(nir_instr *);
   void setRange(const nir_def *, const Range&);
   Range findRange(const nir_def *) const;

   static bool isMovable(const nir_instr *);
   static bool isBarrier(const nir_instr *);

   nir_function_impl *const impl;
   std::vector<const nir_def *> defs; // by index
   std::vector<int> regs; // number of NIR registers in use, by block

   // for the current block
   nir_block *block;
   std::vector<nir_instr *> instrs; // in the original order
   std::vector<int> pos; // where they are now: after so many of instrs
   std::vector<int> fetchId; // in the new order, -1 if it isn't a fetch
   std::vector<Range> ranges; // by index of the nir_def
   std::vector<Change> changes;
   std::vector<nir_instr *> slice; // a fetch and what it needs
   std::vector<nir_instr *> order; // the new one
   Pressure pressure;
   int fetches;
   int waited; // This fetch and all before it are complete.
   bool full;
};

Scheduler::Scheduler(nir_function_impl *impl) : impl(impl),
   defs(impl->ssa_alloc, NULL), ranges(impl->ssa_alloc)
{
   DefList list;

   // Nothing in here moves instructions to other blocks, so this stays valid.
   nir_metadata_require(impl, (nir_metadata)(nir_metadata_live_defs |
                                             nir_metadata_block_index));

   nir_foreach_block(b, impl)
      nir_foreach_instr(instr, b)
         nir_foreach_def(instr, addDef, &list);
   for (const nir_def *def : list)
      defs[def->index] = def;

   regs.assign(impl->num_blocks, 0);
   nir_foreach_reg_decl(decl, impl) {
      const int size = nir_intrinsic_num_components(decl) *
         MAX2(nir_intrinsic_num_array_elems(decl), 1) *
         (nir_intrinsic_bit_size(decl) == 64 ? 2 : 1);
      unsigned first = impl->num_blocks, last = 0;

      nir_foreach_use(src, &decl->def) {
         const unsigned b = nir_src_use_instr(src)->block->index;
         first = MIN2(first, b);
         last = MAX2(last, b);
      }
      for (unsigned b = first; b < impl->num_blocks && b <= last; ++b)
         regs[b] += size;
   }
}

Scheduler::Order
Scheduler::getOrder() const
{
   Order list;

   nir_foreach_block(b, impl)
      nir_foreach_instr(instr, b)
         list.push_back(instr);
   return list;
}

void
Scheduler::setOrder(const Order& list)
{
   for (nir_instr *instr : list) {
      exec_node_remove(&instr->node);
      exec_list_push_tail(&instr->block->instr_list, &instr->node);
   }
}

int
Scheduler::getPressure() const
{
   std::vector<bool> live(impl->ssa_alloc);
   DefList list;
   int max = 0;

   nir_foreach_block(b, impl) {
      int count = regs[b->index];
      auto setLive = [&](const nir_def *def, bool value) {
         if (live[def->index] != value) {
            live[def->index] = value;
            count += value ? getSize(def) : -getSize(def);
         }
      };

      U_SPARSE_BITSET_FOREACH_SET(&b->live_out, i)
         setLive(defs[i], true);
      if (nir_if *nif = nir_block_get_following_if(b))
         setLive(nif->condition.ssa, true);
      max = MAX2(max, count);

      nir_foreach_instr_reverse(instr, b) {
         list.clear();
         nir_foreach_def(instr, addDef, &list);
         for (const nir_def *def : list) {
            setLive(def, true); // if nothing uses it
            max = MAX2(max, count);
            setLive(def, false);
         }
         list.clear();
         nir_foreach_src(instr, addSrc, &list);
         for (const nir_def *def : list)
            setLive(def, true);
         max = MAX2(max, count);
      }
      U_SPARSE_BITSET_FOREACH_SET(&b->live_in, i)
         setLive(defs[i], false);
   }
   return max;
}

// This lets a thread wait whenever the next instruction has to. The code will be
// scheduled again later, but looking ahead here made worse choices.
float
Scheduler::estimateTime(int pressure) const
{
   std::vector<int> ready(impl->ssa_alloc, 0);
   DefList srcs;
   int time = 0, count = 0, fetches = 0;

   nir_foreach_block(b, impl) {
      nir_foreach_instr(instr, b) {
         if (instr->type == nir_instr_type_load_const)
            continue;
         srcs.clear();
         nir_foreach_src(instr, addSrc, &srcs);
         for (const nir_def *def : srcs)
            time = MAX2(time, ready[def->index]);
         if (instr->type == nir_instr_type_tex) {
            ready[nir_instr_as_tex(instr)->def.index] = time + fetchLatency;
            ++fetches;
         }
         ++time;
         ++count;
      }
   }

   // The warps wait for memory at the same time, but they share the ALUs, which
   // do about 3 scalar operations per cycle, and the texture units.
   return MAX3((float)time / getWarps(pressure), count / 3.0f,
               (float)fetches * fetchLatency / maxFetches);
}

bool
Scheduler::isMovable(const nir_instr *instr)
{
   switch (instr->type) {
   case nir_instr_type_alu:
   case nir_instr_type_load_const:
   case nir_instr_type_undef:
   case nir_instr_type_tex:
      return true;
   case nir_instr_type_intrinsic:
      return nir_intrinsic_can_reorder(
         nir_instr_as_intrinsic(const_cast<nir_instr *>(instr)));
   default:
      return false;
   }
}

// Fetches don't move across these.
bool
Scheduler::isBarrier(const nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic)
      return instr->type == nir_instr_type_jump;

   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_demote:
   case nir_intrinsic_demote_if:
   case nir_intrinsic_terminate:
   case nir_intrinsic_terminate_if:
      // It's better not to fetch anything for discarded pixels.
   case nir_intrinsic_barrier:
   case nir_intrinsic_begin_invocation_interlock:
   case nir_intrinsic_end_invocation_interlock:
      return true;
   default:
      return false;
   }
}

Scheduler::Range
Scheduler::findRange(const nir_def *def) const
{
   const nir_instr *instr = nir_def_instr(def);
   Range range = { 0, -1 };

   if (instr->block == block)
      range.first = range.last = pos[instr->index];

   if (u_sparse_bitset_test(&block->live_out, def->index)) {
      range.last = instrs.size();
   } else {
      nir_foreach_use_including_if(src, def) {
         if (nir_src_is_if(src)) {
            if (nir_src_use_if(src) == nir_block_get_following_if(block))
               range.last = instrs.size();
         } else if (nir_src_use_instr(src)->block == block) {
            range.last = MAX2(range.last, pos[nir_src_use_instr(src)->index] - 1);
         }
      }
   }
   return range;
}

void
Scheduler::setRange(const nir_def *def, const Range& range)
{
   Range& old = ranges[def->index];
   const int size = getSize(def);

   pressure.add(old.first, old.last, -size);
   pressure.add(range.first, range.last, size);
   old = range;
}

// Find a fetch and everything it needs that isn't there yet.
bool
Scheduler::addToSlice(nir_instr *instr, int now)
{
   DefList srcs;

   if (std::find(slice.begin(), slice.end(), instr) != slice.end())
      return true;
   if (!isMovable(instr) || slice.size() == 64 ||
       (instr->type == nir_instr_type_tex && !slice.empty()))
      return false;
   slice.push_back(instr);

   nir_foreach_src(instr, addSrc, &srcs);
   for (const nir_def *def : srcs) {
      nir_instr *src = const_cast<nir_instr *>(nir_def_instr(def));
      if (src->block != block)
         continue;
      if (pos[src->index] > now) {
         if (!addToSlice(src, now))
            return false;
      } else if (fetchId[src->index] > waited) {
         return false; // This would have to wait.
      }
   }
   return true;
}

void
Scheduler::append(nir_instr *instr)
{
   DefList srcs;

   nir_foreach_src(instr, addSrc, &srcs);
   for (const nir_def *def : srcs) {
      const nir_instr *src = nir_def_instr(def);
      if (src->block == block)
         waited = MAX2(waited, fetchId[src->index]);
   }
   if (instr->type == nir_instr_type_tex)
      fetchId[instr->index] = fetches++;
   order.push_back(instr);
}

// Put a fetch in front of instrs[now], unless that needs too many registers.
bool
Scheduler::moveFetch(nir_instr *tex, int now, int limit)
{
   DefList values;

   slice.clear();
   if (!addToSlice(tex, now))
      return false;
   std::sort(slice.begin(), slice.end(),
             [](const nir_instr *a, const nir_instr *b) {
      return a->index < b->index;
   });

   for (nir_instr *instr : slice) {
      nir_foreach_def(instr, addDef, &values);
      nir_foreach_src(instr, addSrc, &values);
      pos[instr->index] = now;
   }
   changes.clear();
   for (const nir_def *def : values) {
      if (!getSize(def))
         continue;
      changes.push_back({ def, ranges[def->index] });
      setRange(def, findRange(def));
   }

   if (pressure.getMax() > limit) {
      for (size_t i = changes.size(); i-- > 0;)
         setRange(changes[i].def, changes[i].old);
      for (nir_instr *instr : slice)
         pos[instr->index] = instr->index + 1;
      full = true;
      return false;
   }
   for (nir_instr *instr : slice)
      append(instr);
   return true;
}

void
Scheduler::moveFetches(nir_block *b, int limit)
{
   std::vector<nir_instr *> texs; // until the next barrier
   DefList live;
   int end = 0; // of texs
   int waitedBefore = -1;

   block = b;
   instrs.clear();
   pos.clear();
   nir_foreach_instr(instr, block) {
      instr->index = instrs.size();
      instrs.push_back(instr);
      pos.push_back(instrs.size());
      nir_foreach_def(instr, addDef, &live);
   }
   U_SPARSE_BITSET_FOREACH_SET(&block->live_in, i)
      live.push_back(defs[i]);

   const int count = instrs.size();

   pressure.init(count + 1);
   pressure.add(0, count, regs[block->index]);
   for (const nir_def *def : live) {
      ranges[def->index] = { 0, -1 };
      setRange(def, findRange(def));
   }

   fetchId.assign(count, -1);
   order.clear();
   fetches = 0;
   waited = -1;

   for (int i = 0; i < count; ++i) {
      bool tryAgain = waited != waitedBefore;

      if (i == end) {
         texs.clear();
         do {
            if (instrs[end]->type == nir_instr_type_tex)
               texs.push_back(instrs[end]);
         } while (!isBarrier(instrs[end++]) && end < count);
         tryAgain = true;
      }

      // When a fetch is complete, its registers are free soon. The next ones
      // can start then, and also the ones that need its result.
      if (tryAgain) {
         int tries = 16;

         waitedBefore = waited;
         full = false;
         for (auto it = texs.begin(); it != texs.end() && !full && tries;) {
            if (pos[(*it)->index] <= i || moveFetch(*it, i, limit)) {
               it = texs.erase(it);
            } else {
               ++it;
               --tries;
            }
         }
      }
      if (pos[i] > i)
         append(instrs[i]);
   }
   assert(order.size() == instrs.size());
   setOrder(order);
}

void
Scheduler::moveFetches(int limit)
{
   nir_foreach_block(b, impl) {
      nir_foreach_instr(instr, b) {
         if (instr->type == nir_instr_type_tex) {
            moveFetches(b, limit);
            break;
         }
      }
   }
}

} // unnamed namespace

bool
nv50_ir_nir_schedule(nir_shader *nir)
{
   const nir_schedule_options options = {
      /* live scalar channels */
      .threshold = 32,
   };
   nir_function_impl *const impl = nir_shader_get_entrypoint(nir);
   Scheduler sched(impl);
   const Scheduler::Order original = sched.getOrder();

   nir_schedule(nir, &options);

   const int pressure = sched.getPressure();
   if (getWarps(pressure) == 64)
      return true;

   Scheduler::Order best = sched.getOrder();
   float time = sched.estimateTime(pressure);

   sched.setOrder(original);
   const int needed = sched.getPressure();
   if (pressure > 255) {
      // That would have to spill, so nearly anything else is better.
      best = original;
      time = sched.estimateTime(needed);
   }
   // NIR says little about the final code, so there has to be a difference.
   time *= 0.97f;

   for (const int limit : pressureLimits) {
      if (needed > limit)
         continue;
      sched.setOrder(original);
      sched.moveFetches(limit);

      const float t = sched.estimateTime(sched.getPressure());
      if (t < time) {
         time = t;
         best = sched.getOrder();
      }
   }
   sched.setOrder(best);

   return nir_progress(true, impl, nir_metadata_control_flow);
}
