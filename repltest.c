#include "types.h"
#include "user.h"

#define FRAME_COUNT 16
#define GHOST_COUNT 16
#define MAX_REFERENCES 512
#define LFU_AGING_INTERVAL 16
#define LFU_MAX_FREQUENCY 255

struct cache2q {
  int a1in[FRAME_COUNT];
  int a1in_count;
  int am[FRAME_COUNT];
  int am_count;
  int a1out[GHOST_COUNT];
  int a1out_count;
  int misses;
};

struct s3_entry {
  int page;
  int frequency;
};

struct cache_s3fifo {
  struct s3_entry small[FRAME_COUNT];
  int small_count;
  struct s3_entry main_queue[FRAME_COUNT];
  int main_count;
  int ghost[GHOST_COUNT];
  int ghost_count;
  int misses;
};

struct lfu_frame {
  int page;
  int frequency;
  uint inserted_at;
};

struct cache_arc {
  int t1[FRAME_COUNT];
  int t1_count;
  int t2[FRAME_COUNT];
  int t2_count;
  int b1[FRAME_COUNT];
  int b1_count;
  int b2[FRAME_COUNT];
  int b2_count;
  int target;
  int misses;
};

static int references[MAX_REFERENCES];
static int fifo_frames[FRAME_COUNT];

static int percent_basis_points(int saved, int baseline);

static int
find_page(int *queue, int count, int page)
{
  int i;

  for(i = 0; i < count; i++)
    if(queue[i] == page)
      return i;
  return -1;
}

static int
remove_page(int *queue, int *count, int index)
{
  int page, i;

  page = queue[index];
  for(i = index; i + 1 < *count; i++)
    queue[i] = queue[i + 1];
  (*count)--;
  return page;
}

static void
append_page(int *queue, int *count, int page)
{
  queue[*count] = page;
  (*count)++;
}

static int
find_s3_entry(struct s3_entry *queue, int count, int page)
{
  int i;

  for(i = 0; i < count; i++)
    if(queue[i].page == page)
      return i;
  return -1;
}

static struct s3_entry
remove_s3_entry(struct s3_entry *queue, int *count, int index)
{
  struct s3_entry entry;
  int i;

  entry = queue[index];
  for(i = index; i + 1 < *count; i++)
    queue[i] = queue[i + 1];
  (*count)--;
  return entry;
}

static void
append_s3_entry(struct s3_entry *queue, int *count, int page, int frequency)
{
  queue[*count].page = page;
  queue[*count].frequency = frequency;
  (*count)++;
}

static void
add_s3_ghost(struct cache_s3fifo *cache, int page, int ghost_limit)
{
  int index;

  index = find_page(cache->ghost, cache->ghost_count, page);
  if(index >= 0)
    remove_page(cache->ghost, &cache->ghost_count, index);
  if(cache->ghost_count == ghost_limit)
    remove_page(cache->ghost, &cache->ghost_count, 0);
  append_page(cache->ghost, &cache->ghost_count, page);
}

static void
make_s3_main_room(struct cache_s3fifo *cache, int main_limit,
                 int ghost_limit)
{
  struct s3_entry entry;

  while(cache->main_count >= main_limit){
    entry = remove_s3_entry(cache->main_queue, &cache->main_count, 0);
    if(entry.frequency > 0){
      entry.frequency--;
      cache->main_queue[cache->main_count++] = entry;
    } else {
      add_s3_ghost(cache, entry.page, ghost_limit);
    }
  }
}

static int
simulate_s3fifo(int count, int frame_count)
{
  struct cache_s3fifo cache;
  struct s3_entry entry;
  int i, index, page, small_limit, main_limit, ghost_limit;

  memset(&cache, 0, sizeof(cache));
  small_limit = (frame_count + 9) / 10;
  if(small_limit < 1)
    small_limit = 1;
  main_limit = frame_count - small_limit;
  ghost_limit = frame_count;

  for(i = 0; i < count; i++){
    page = references[i];
    index = find_s3_entry(cache.small, cache.small_count, page);
    if(index >= 0){
      if(cache.small[index].frequency < 3)
        cache.small[index].frequency++;
      continue;
    }
    index = find_s3_entry(cache.main_queue, cache.main_count, page);
    if(index >= 0){
      if(cache.main_queue[index].frequency < 3)
        cache.main_queue[index].frequency++;
      continue;
    }

    cache.misses++;
    index = find_page(cache.ghost, cache.ghost_count, page);
    if(index >= 0){
      remove_page(cache.ghost, &cache.ghost_count, index);
      make_s3_main_room(&cache, main_limit, ghost_limit);
      append_s3_entry(cache.main_queue, &cache.main_count, page, 0);
      continue;
    }

    if(cache.small_count == small_limit){
      entry = remove_s3_entry(cache.small, &cache.small_count, 0);
      if(entry.frequency > 0){
        make_s3_main_room(&cache, main_limit, ghost_limit);
        cache.main_queue[cache.main_count++] = entry;
      } else {
        add_s3_ghost(&cache, entry.page, ghost_limit);
      }
    } else if(cache.small_count + cache.main_count == frame_count){
      make_s3_main_room(&cache, main_limit, ghost_limit);
    }
    append_s3_entry(cache.small, &cache.small_count, page, 0);
  }
  return cache.misses;
}

static int
simulate_lfu_aging(int count, int frame_count)
{
  struct lfu_frame frames[FRAME_COUNT];
  int i, j, victim, used, misses;
  uint insertion_sequence;

  memset(frames, 0, sizeof(frames));
  used = 0;
  misses = 0;
  insertion_sequence = 0;
  for(i = 0; i < count; i++){
    if(i > 0 && i % LFU_AGING_INTERVAL == 0)
      for(j = 0; j < used; j++)
        frames[j].frequency >>= 1;

    for(j = 0; j < used; j++)
      if(frames[j].page == references[i])
        break;
    if(j < used){
      if(frames[j].frequency < LFU_MAX_FREQUENCY)
        frames[j].frequency++;
      continue;
    }

    misses++;
    if(used < frame_count){
      victim = used++;
    } else {
      victim = 0;
      for(j = 1; j < used; j++)
        if(frames[j].frequency < frames[victim].frequency ||
           (frames[j].frequency == frames[victim].frequency &&
            frames[j].inserted_at < frames[victim].inserted_at))
          victim = j;
    }
    frames[victim].page = references[i];
    frames[victim].frequency = 1;
    frames[victim].inserted_at = insertion_sequence++;
  }
  return misses;
}

static void
arc_add_ghost(int *queue, int *queue_count, int page, int frame_count)
{
  if(*queue_count == frame_count)
    remove_page(queue, queue_count, 0);
  append_page(queue, queue_count, page);
}

static void
arc_replace(struct cache_arc *cache, int frame_count, int from_b2)
{
  int page;

  if(cache->t1_count > 0 &&
     (cache->t1_count > cache->target ||
      (from_b2 && cache->t1_count == cache->target) ||
      cache->t2_count == 0)){
    page = remove_page(cache->t1, &cache->t1_count, 0);
    arc_add_ghost(cache->b1, &cache->b1_count, page, frame_count);
  } else if(cache->t2_count > 0){
    page = remove_page(cache->t2, &cache->t2_count, 0);
    arc_add_ghost(cache->b2, &cache->b2_count, page, frame_count);
  } else if(cache->t1_count > 0){
    page = remove_page(cache->t1, &cache->t1_count, 0);
    arc_add_ghost(cache->b1, &cache->b1_count, page, frame_count);
  }
}

static int
simulate_arc(int count, int frame_count)
{
  struct cache_arc cache;
  int i, index, page, delta, total;

  memset(&cache, 0, sizeof(cache));
  for(i = 0; i < count; i++){
    page = references[i];
    index = find_page(cache.t1, cache.t1_count, page);
    if(index >= 0){
      remove_page(cache.t1, &cache.t1_count, index);
      append_page(cache.t2, &cache.t2_count, page);
      continue;
    }
    index = find_page(cache.t2, cache.t2_count, page);
    if(index >= 0){
      remove_page(cache.t2, &cache.t2_count, index);
      append_page(cache.t2, &cache.t2_count, page);
      continue;
    }

    cache.misses++;
    index = find_page(cache.b1, cache.b1_count, page);
    if(index >= 0){
      delta = cache.b1_count == 0 ? 1 :
        cache.b2_count / cache.b1_count;
      if(delta < 1)
        delta = 1;
      cache.target += delta;
      if(cache.target > frame_count)
        cache.target = frame_count;
      remove_page(cache.b1, &cache.b1_count, index);
      arc_replace(&cache, frame_count, 0);
      append_page(cache.t2, &cache.t2_count, page);
      continue;
    }

    index = find_page(cache.b2, cache.b2_count, page);
    if(index >= 0){
      delta = cache.b2_count == 0 ? 1 :
        cache.b1_count / cache.b2_count;
      if(delta < 1)
        delta = 1;
      cache.target -= delta;
      if(cache.target < 0)
        cache.target = 0;
      remove_page(cache.b2, &cache.b2_count, index);
      arc_replace(&cache, frame_count, 1);
      append_page(cache.t2, &cache.t2_count, page);
      continue;
    }

    if(cache.t1_count + cache.b1_count == frame_count){
      if(cache.t1_count < frame_count){
        if(cache.b1_count > 0)
          remove_page(cache.b1, &cache.b1_count, 0);
        arc_replace(&cache, frame_count, 0);
      } else {
        page = remove_page(cache.t1, &cache.t1_count, 0);
        arc_add_ghost(cache.b1, &cache.b1_count, page, frame_count);
      }
    } else {
      total = cache.t1_count + cache.t2_count +
        cache.b1_count + cache.b2_count;
      if(total >= frame_count){
        if(total == 2 * frame_count){
          if(cache.b2_count > 0)
            remove_page(cache.b2, &cache.b2_count, 0);
          else if(cache.b1_count > 0)
            remove_page(cache.b1, &cache.b1_count, 0);
        }
        arc_replace(&cache, frame_count, 0);
      }
    }
    append_page(cache.t1, &cache.t1_count, page);
  }
  return cache.misses;
}

static void
add_ghost(struct cache2q *cache, int page)
{
  int index;

  index = find_page(cache->a1out, cache->a1out_count, page);
  if(index >= 0)
    remove_page(cache->a1out, &cache->a1out_count, index);
  if(cache->a1out_count == GHOST_COUNT)
    remove_page(cache->a1out, &cache->a1out_count, 0);
  append_page(cache->a1out, &cache->a1out_count, page);
}

static void
evict_2q(struct cache2q *cache, int a1in_limit)
{
  if(cache->a1in_count >= a1in_limit || cache->am_count == 0){
    add_ghost(cache, remove_page(cache->a1in, &cache->a1in_count, 0));
  } else if(cache->am_count > 0){
    remove_page(cache->am, &cache->am_count, 0);
  }
}

static int
simulate_fifo_frames(int count, int frame_count)
{
  int i, j, resident, next, misses;

  resident = 0;
  next = 0;
  misses = 0;
  for(i = 0; i < count; i++){
    for(j = 0; j < resident; j++)
      if(fifo_frames[j] == references[i])
        break;
    if(j < resident)
      continue;

    misses++;
    if(resident < frame_count){
      fifo_frames[resident++] = references[i];
    } else {
      fifo_frames[next] = references[i];
      next = (next + 1) % frame_count;
    }
  }
  return misses;
}

static int
simulate_2q(int count, int frame_count)
{
  struct cache2q cache;
  int i, index, page, ghost_hit, a1in_limit;

  memset(&cache, 0, sizeof(cache));
  a1in_limit = frame_count / 4;
  if(a1in_limit < 1)
    a1in_limit = 1;
  for(i = 0; i < count; i++){
    page = references[i];
    index = find_page(cache.am, cache.am_count, page);
    if(index >= 0){
      remove_page(cache.am, &cache.am_count, index);
      append_page(cache.am, &cache.am_count, page);
      continue;
    }
    if(find_page(cache.a1in, cache.a1in_count, page) >= 0)
      continue;

    cache.misses++;
    index = find_page(cache.a1out, cache.a1out_count, page);
    ghost_hit = index >= 0;
    if(ghost_hit)
      remove_page(cache.a1out, &cache.a1out_count, index);

    if(ghost_hit){
      if(cache.a1in_count + cache.am_count == frame_count)
        evict_2q(&cache, a1in_limit);
      append_page(cache.am, &cache.am_count, page);
    } else {
      if(cache.a1in_count == a1in_limit)
        add_ghost(&cache,
                  remove_page(cache.a1in, &cache.a1in_count, 0));
      if(cache.a1in_count + cache.am_count == frame_count)
        evict_2q(&cache, a1in_limit);
      append_page(cache.a1in, &cache.a1in_count, page);
    }
  }
  return cache.misses;
}

static void
add_reference(int *count, int page)
{
  if(*count >= MAX_REFERENCES){
    printf(1, "REPLTEST_FAIL trace too large\n");
    exit();
  }
  references[(*count)++] = page;
}

static void
run_trace(char *name, int references_count)
{
  int fifo_misses, twoq_misses, saved, improvement;
  int s3fifo_misses, lfu_misses, arc_misses;

  fifo_misses = simulate_fifo_frames(references_count, FRAME_COUNT);
  twoq_misses = simulate_2q(references_count, FRAME_COUNT);
  saved = fifo_misses - twoq_misses;
  improvement = percent_basis_points(saved, fifo_misses);
  printf(1, "REPLRESULT workload=%s frames=%d accesses=%d fifo_misses=%d "
         "twoq_misses=%d winner=%s improvement_basis_points=%d\n",
         name, FRAME_COUNT, references_count, fifo_misses, twoq_misses,
         saved > 0 ? "2Q" : saved < 0 ? "FIFO" : "tie",
         improvement);
  s3fifo_misses = simulate_s3fifo(references_count, FRAME_COUNT);
  saved = twoq_misses - s3fifo_misses;
  improvement = percent_basis_points(saved, twoq_misses);
  printf(1, "S3RESULT workload=%s frames=%d accesses=%d twoq_misses=%d "
         "s3fifo_misses=%d winner=%s improvement_basis_points=%d\n",
         name, FRAME_COUNT, references_count, twoq_misses, s3fifo_misses,
         saved > 0 ? "S3-FIFO" : saved < 0 ? "2Q" : "tie",
         improvement);
  lfu_misses = simulate_lfu_aging(references_count, FRAME_COUNT);
  saved = s3fifo_misses - lfu_misses;
  improvement = percent_basis_points(saved, s3fifo_misses);
  printf(1, "LFURESULT workload=%s frames=%d accesses=%d s3fifo_misses=%d "
         "lfu_aging_misses=%d winner=%s improvement_basis_points=%d\n",
         name, FRAME_COUNT, references_count, s3fifo_misses, lfu_misses,
         saved > 0 ? "LFU-Aging" : saved < 0 ? "S3-FIFO" : "tie",
         improvement);
  arc_misses = simulate_arc(references_count, FRAME_COUNT);
  saved = lfu_misses - arc_misses;
  improvement = percent_basis_points(saved, lfu_misses);
  printf(1, "ARCRESULT workload=%s frames=%d accesses=%d "
         "lfu_aging_misses=%d arc_misses=%d winner=%s "
         "improvement_basis_points=%d\n",
         name, FRAME_COUNT, references_count, lfu_misses, arc_misses,
         saved > 0 ? "ARC" : saved < 0 ? "LFU-Aging" : "tie",
         improvement);
}

static void
run_trace_with_frames(char *name, int references_count, int frame_count)
{
  int fifo_misses, twoq_misses, saved, improvement;
  int s3fifo_misses, lfu_misses, arc_misses;

  fifo_misses = simulate_fifo_frames(references_count, frame_count);
  twoq_misses = simulate_2q(references_count, frame_count);
  saved = fifo_misses - twoq_misses;
  improvement = percent_basis_points(saved, fifo_misses);
  printf(1, "REPLRESULT workload=%s frames=%d accesses=%d fifo_misses=%d "
         "twoq_misses=%d winner=%s improvement_basis_points=%d\n",
         name, frame_count, references_count, fifo_misses, twoq_misses,
         saved > 0 ? "2Q" : saved < 0 ? "FIFO" : "tie",
         improvement);
  s3fifo_misses = simulate_s3fifo(references_count, frame_count);
  saved = twoq_misses - s3fifo_misses;
  improvement = percent_basis_points(saved, twoq_misses);
  printf(1, "S3RESULT workload=%s frames=%d accesses=%d twoq_misses=%d "
         "s3fifo_misses=%d winner=%s improvement_basis_points=%d\n",
         name, frame_count, references_count, twoq_misses, s3fifo_misses,
         saved > 0 ? "S3-FIFO" : saved < 0 ? "2Q" : "tie",
         improvement);
  lfu_misses = simulate_lfu_aging(references_count, frame_count);
  saved = s3fifo_misses - lfu_misses;
  improvement = percent_basis_points(saved, s3fifo_misses);
  printf(1, "LFURESULT workload=%s frames=%d accesses=%d s3fifo_misses=%d "
         "lfu_aging_misses=%d winner=%s improvement_basis_points=%d\n",
         name, frame_count, references_count, s3fifo_misses, lfu_misses,
         saved > 0 ? "LFU-Aging" : saved < 0 ? "S3-FIFO" : "tie",
         improvement);
  arc_misses = simulate_arc(references_count, frame_count);
  saved = lfu_misses - arc_misses;
  improvement = percent_basis_points(saved, lfu_misses);
  printf(1, "ARCRESULT workload=%s frames=%d accesses=%d "
         "lfu_aging_misses=%d arc_misses=%d winner=%s "
         "improvement_basis_points=%d\n",
         name, frame_count, references_count, lfu_misses, arc_misses,
         saved > 0 ? "ARC" : saved < 0 ? "LFU-Aging" : "tie",
         improvement);
}

static uint
random_next(uint *state)
{
  *state = *state * 1664525 + 1013904223;
  return *state;
}

static int
percent_basis_points(int saved, int baseline)
{
  int scaled;

  if(baseline == 0)
    return 0;
  scaled = (saved < 0 ? -saved : saved) * 10000;
  scaled = (scaled + baseline / 2) / baseline;
  return saved < 0 ? -scaled : scaled;
}

static void
scan_trace(void)
{
  int count, i, pass;

  count = 0;
  for(pass = 0; pass < 4; pass++)
    for(i = 0; i < 64; i++)
      add_reference(&count, i);
  run_trace("scan", count);
}

static void
hotset_scan_trace(void)
{
  int count, epoch, repeat, page;

  count = 0;
  for(epoch = 0; epoch < 8; epoch++){
    for(repeat = 0; repeat < 3; repeat++)
      for(page = 0; page < 8; page++)
        add_reference(&count, page);
    for(page = 0; page < 8; page++)
      add_reference(&count, 8 + epoch * 8 + page);
  }
  run_trace("hotset_scan", count);
}

static void
classic_loop_trace(void)
{
  int count, i, pass;

  count = 0;
  for(pass = 0; pass < 16; pass++)
    for(i = 0; i < 8; i++)
      add_reference(&count, i);
  run_trace("classic_loop", count);
}

static void
classic_belady_trace(void)
{
  int sequence[] = {1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5};
  int i, count;

  count = 0;
  for(i = 0; i < sizeof(sequence) / sizeof(sequence[0]); i++)
    add_reference(&count, sequence[i]);
  run_trace_with_frames("belady_classic_3f", count, 3);
  run_trace_with_frames("belady_classic_4f", count, 4);
}

static void
locality_trace(void)
{
  int count, i, page;
  uint state;

  count = 0;
  state = 0x323;
  for(i = 0; i < 256; i++){
    page = random_next(&state);
    if(i % 5 == 4)
      add_reference(&count, 8 + page % 64);
    else
      add_reference(&count, page % 8);
  }
  run_trace("locality_80_20", count);
}

static void
cyclic_trace(void)
{
  int count, i, pass;

  count = 0;
  for(pass = 0; pass < 8; pass++)
    for(i = 0; i < 17; i++)
      add_reference(&count, i);
  run_trace("cyclic_17_pages", count);
}

static void
random_trace(void)
{
  int count, i;
  uint state;

  count = 0;
  state = 0x323;
  for(i = 0; i < 256; i++)
    add_reference(&count, random_next(&state) % 64);
  run_trace("random_64_pages", count);
}

int
main(int argc, char **argv)
{
  scan_trace();
  hotset_scan_trace();
  classic_loop_trace();
  classic_belady_trace();
  locality_trace();
  cyclic_trace();
  random_trace();
  printf(1, "REPLTEST_PASS\n");
  exit();
  return 0;
}
