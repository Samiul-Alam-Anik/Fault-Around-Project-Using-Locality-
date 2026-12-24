#ifndef FAULTSTATS_H
#define FAULTSTATS_H

#include "types.h"

struct faultstats {
  uint page_faults;
  uint disk_reads;
  uint pages_mapped;
  uint fault_around_pages;
  uint alloc_failures;
};

#endif
