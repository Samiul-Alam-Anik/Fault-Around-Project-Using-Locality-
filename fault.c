#include "types.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "mmu.h"
#include "proc.h"
#include "x86.h"
#include "faultstats.h"

#ifndef FAULT_POLICY
#define FAULT_POLICY 0
#endif

#ifndef FAULT_ABLATION
#define FAULT_ABLATION 0
#endif

int
handle_page_fault(struct trapframe *tf)
{
  struct proc *p;
  uint va, before, after, mapped, around;
#if FAULT_POLICY == 3 && FAULT_ABLATION == 0
  uint page, span;
  int direction, streak;
#endif

  p = myproc();
  va = rcr2();
  if(p == 0 || (tf->cs & 3) != DPL_USER || (tf->err & 1) != 0 ||
     va >= p->sz || va >= KERNBASE)
    return -1;

  before = 0;
  after = 0;
#if FAULT_POLICY == 3 && FAULT_ABLATION == 0
  page = PGROUNDDOWN(va);
  direction = 0;
  streak = 0;
#endif

#if FAULT_POLICY == 1
#if FAULT_ABLATION == 1
  after = 0;
#else
  after = 1;
#endif
#elif FAULT_POLICY == 2
#if FAULT_ABLATION == 1
  after = 1;
#elif FAULT_ABLATION == 2
  after = 0;
#else
  after = 3;
#endif
#elif FAULT_POLICY == 3
#if FAULT_ABLATION == 1
  after = 1;
#elif FAULT_ABLATION == 0
  if(p->fault_last_span != 0){
    span = p->fault_last_span * PGSIZE;
    if(page == p->fault_last_page + span)
      direction = 1;
    else if(p->fault_last_page >= span &&
            page == p->fault_last_page - span)
      direction = -1;
    if(direction != 0)
      streak = p->fault_direction == direction ?
        p->fault_seq_streak + 1 : 1;
  }
  if(streak >= 2){
    if(direction > 0)
      after = 3;
    else
      before = 3;
  } else if(streak == 1){
    if(direction > 0)
      after = 1;
    else
      before = 1;
  }
#endif
#elif FAULT_POLICY == 4
#if FAULT_ABLATION == 1
  after = 1;
#elif FAULT_ABLATION == 2
  before = 0;
  after = 0;
#else
  before = 1;
  after = 1;
#endif
#else
  if(FAULT_POLICY != 0)
    return -1;
#endif

  if(mapfaultuvm(p->pgdir, p->sz, va, before, after,
                 &mapped, &around) < 0)
    return -1;
  faultstats_record_mapping(mapped, around);

#if FAULT_POLICY == 3 && FAULT_ABLATION == 0
  p->fault_last_page = page;
  p->fault_last_span = before + after + 1;
  p->fault_direction = direction;
  p->fault_seq_streak = streak;
#endif
  return 0;
}

void
fault_policy_reset(struct proc *p)
{
  p->fault_last_page = 0;
  p->fault_last_span = 0;
  p->fault_direction = 0;
  p->fault_seq_streak = 0;
}
