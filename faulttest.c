#include "types.h"
#include "user.h"
#include "faultstats.h"
#include "fcntl.h"

#define PGSIZE 4096
#define MAX_PAGES 512

static uint page_order[MAX_PAGES];

static uint
gcd(uint a, uint b)
{
  uint t;

  while(b != 0){
    t = a % b;
    a = b;
    b = t;
  }
  return a;
}

static uint
random_next(uint *state)
{
  *state = *state * 1664525 + 1013904223;
  return *state;
}

static void
touch_page(char *base, uint page, uint value, uint *checksum)
{
  volatile uint *word;

  word = (volatile uint*)(base + page * PGSIZE);
  *word = value + 1;
  *checksum += *word;
}

static void
fail(char *message)
{
  printf(1, "FAULTTEST_FAIL %s\n", message);
  exit();
}

int
main(int argc, char **argv)
{
  char *pattern, *base;
  int pages, i, start, step, index, fd, nread;
  uint state, checksum, ticks0, elapsed;
  struct faultstats stats;

  if(argc < 2){
    fail("usage: faulttest pattern pages");
    return 1;
  }
  pattern = argv[1];
  pages = argc > 2 ? atoi(argv[2]) : 32;
  if(strcmp(pattern, "guard") == 0){
    uint stack_end;

    stack_end = (uint)sbrk(0);
    if(resetfaultstats() < 0)
      fail("could not reset statistics");
    printf(1, "FAULTTEST_EXPECTED guard\n");
    *(volatile uint*)(stack_end - 2 * PGSIZE) = 1;
    fail("guard page was accessible");
  }
  if(strcmp(pattern, "small") == 0 && pages > 4)
    pages = 4;
  if(strcmp(pattern, "large") == 0 && pages < 128)
    pages = 256;
  if(pages < 1 || pages > MAX_PAGES)
    fail("page count out of range");

  base = sbrk(pages * PGSIZE);
  if((uint)base == 0xffffffff)
    fail("sbrk failed");

  if(resetfaultstats() < 0)
    fail("could not reset statistics");
  checksum = 0;
  ticks0 = uptime();

  if(strcmp(pattern, "invalid") == 0){
    printf(1, "FAULTTEST_EXPECTED invalid\n");
    *(volatile uint*)(base + pages * PGSIZE) = 1;
    fail("out-of-range page was accessible");
  } else if(strcmp(pattern, "disk") == 0){
    if((fd = open("README", O_RDONLY)) < 0)
      fail("could not open README");
    nread = read(fd, base, PGSIZE);
    close(fd);
    if(nread <= 0 || base[0] == 0)
      fail("disk read into lazy heap failed");
    checksum = nread;
  } else if(strcmp(pattern, "sequential") == 0 ||
     strcmp(pattern, "small") == 0 ||
     strcmp(pattern, "large") == 0){
    for(i = 0; i < pages; i++)
      touch_page(base, i, i, &checksum);
  } else if(strcmp(pattern, "reverse") == 0){
    for(i = pages - 1; i >= 0; i--)
      touch_page(base, i, i, &checksum);
  } else if(strcmp(pattern, "random") == 0){
    state = 0x323;
    for(i = 0; i < pages; i++)
      page_order[i] = i;
    for(i = pages - 1; i > 0; i--){
      index = random_next(&state) % (i + 1);
      start = page_order[i];
      page_order[i] = page_order[index];
      page_order[index] = start;
    }
    for(i = 0; i < pages; i++)
      touch_page(base, page_order[i], i, &checksum);
  } else if(strcmp(pattern, "sparse") == 0){
    for(i = 0; i < pages; i += 8)
      touch_page(base, i, i, &checksum);
  } else if(strcmp(pattern, "clustered") == 0){
    state = 0x323;
    for(i = 0; i < pages; i += 4){
      start = random_next(&state) % pages;
      for(step = 0; step < 4; step++){
        index = (start + step) % pages;
        touch_page(base, index, i + step, &checksum);
      }
    }
  } else if(strcmp(pattern, "strided") == 0){
    step = pages / 4 + 1;
    while(gcd(step, pages) != 1)
      step++;
    index = 3 % pages;
    for(i = 0; i < pages; i++){
      touch_page(base, index, i, &checksum);
      index = (index + step) % pages;
    }
  } else {
    fail("unknown workload");
    return 1;
  }

  elapsed = uptime() - ticks0;
  if(getfaultstats(&stats) < 0)
    fail("could not read statistics");
  printf(1, "FAULTSTATS pattern=%s pages=%d faults=%d disk_reads=%d "
         "mapped=%d around=%d allocfail=%d ticks=%d checksum=%d\n",
         pattern, pages, stats.page_faults, stats.disk_reads,
         stats.pages_mapped, stats.fault_around_pages,
         stats.alloc_failures, elapsed, checksum);
  printf(1, "FAULTTEST_PASS %s\n", pattern);
  exit();
  return 0;
}
