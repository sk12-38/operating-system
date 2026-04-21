#include "threads/thread.h"
#include <debug.h>
#include <stddef.h>
#include <random.h>
#include <stdio.h>
#include <string.h>
#include "devices/timer.h"
#include "threads/flags.h"
#include "threads/fixed-point.h"
#include "threads/interrupt.h"
#include "threads/intr-stubs.h"
#include "threads/palloc.h"
#include "threads/switch.h"
#include "threads/synch.h"
#include "threads/vaddr.h"
#ifdef USERPROG
#include "userprog/process.h"
#endif

/* Random value for struct thread's `magic' member.
   Used to detect stack overflow.  See the big comment at the top
   of thread.h for details. */
#define THREAD_MAGIC 0xcd6abf4b

/* List of processes in THREAD_READY state, that is, processes
   that are ready to run but not actually running. */
static struct list ready_list;

/* List of all processes.  Processes are added to this list
   when they are first scheduled and removed when they exit. */
static struct list all_list;

/* Idle thread. */
static struct thread *idle_thread;

/* Initial thread, the thread running init.c:main(). */
static struct thread *initial_thread;

/* Lock used by allocate_tid(). */
static struct lock tid_lock;

/* Stack frame for kernel_thread(). */
struct kernel_thread_frame 
  {
    void *eip;                  /* Return address. */
    thread_func *function;      /* Function to call. */
    void *aux;                  /* Auxiliary data for function. */
  };

/* Statistics. */
static long long idle_ticks;    /* # of timer ticks spent idle. */
static long long kernel_ticks;  /* # of timer ticks in kernel threads. */
static long long user_ticks;    /* # of timer ticks in user programs. */

/* Scheduling. */
#define TIME_SLICE 4            /* # of timer ticks to give each thread. */
static unsigned thread_ticks;   /* # of timer ticks since last yield. */

/* MLFQS scheduling counters. */
static unsigned mlfqs_recent_cpu_update_counter;  /* Counter for recent_cpu updates. */

/* If false (default), use round-robin scheduler.
   If true, use multi-level feedback queue scheduler.
   Controlled by kernel command-line option "-o mlfqs". */
bool thread_mlfqs;

#ifndef USERPROG
/* If true, enable priority aging.
   Controlled by kernel command-line option "-aging". */
bool thread_prior_aging = false;
#endif

/* System load average (fixed-point). */
static int load_avg;

static void kernel_thread (thread_func *, void *aux);

static void idle (void *aux UNUSED);
static struct thread *running_thread (void);
static struct thread *next_thread_to_run (void);
static void init_thread (struct thread *, const char *name, int priority);
static bool is_thread (struct thread *) UNUSED;
static void *alloc_frame (struct thread *, size_t size);
static void schedule (void);
void thread_schedule_tail (struct thread *prev);
static tid_t allocate_tid (void);
static bool thread_priority_less (const struct list_elem *a,
                                   const struct list_elem *b,
                                   void *aux UNUSED);
static void thread_mlfqs_recalculate_priority (void);
static void thread_mlfqs_update_load_avg (void);
static void thread_mlfqs_update_recent_cpu (void);
#ifndef USERPROG
static void thread_aging (void);
#endif

/* Initializes the threading system by transforming the code
   that's currently running into a thread.  This can't work in
   general and it is possible in this case only because loader.S
   was careful to put the bottom of the stack at a page boundary.

   Also initializes the run queue and the tid lock.

   After calling this function, be sure to initialize the page
   allocator before trying to create any threads with
   thread_create().

   It is not safe to call thread_current() until this function
   finishes. */
void
thread_init (void) 
{
  ASSERT (intr_get_level () == INTR_OFF);

  lock_init (&tid_lock);
  list_init (&ready_list);
  list_init (&all_list);

  /* Set up a thread structure for the running thread. */
  initial_thread = running_thread ();
  init_thread (initial_thread, "main", PRI_DEFAULT);
  initial_thread->status = THREAD_RUNNING;
  initial_thread->tid = allocate_tid ();
}

/* Starts preemptive thread scheduling by enabling interrupts.
   Also creates the idle thread. */
void
thread_start (void) 
{
  /* Create the idle thread. */
  struct semaphore idle_started;
  sema_init (&idle_started, 0);
  thread_create ("idle", PRI_MIN, idle, &idle_started);

  /* Start preemptive thread scheduling. */
  intr_enable ();

  /* Wait for the idle thread to initialize idle_thread. */
  sema_down (&idle_started);
}

/* Called by the timer interrupt handler at each timer tick.
   Thus, this function runs in an external interrupt context. */
void
thread_tick (void) 
{
  struct thread *t = thread_current ();

  /* Update statistics. */
  if (t == idle_thread)
    idle_ticks++;
#ifdef USERPROG
  else if (t->pagedir != NULL)
    user_ticks++;
#endif
  else
    kernel_ticks++;

  /* Enforce preemption. */
  thread_ticks++;
  if (thread_ticks >= TIME_SLICE)
    intr_yield_on_return ();

  if (thread_mlfqs)
    {
      /* Increment recent_cpu for running thread (not idle). */
      if (t != idle_thread)
        t->recent_cpu = FP_ADD_INT (t->recent_cpu, 1);

      /* Recalculate priority every 4 ticks. */
      if (thread_ticks % TIME_SLICE == 0)
        {
          thread_mlfqs_recalculate_priority ();
          
          /* Check if we should preempt. */
          if (t != idle_thread && !list_empty (&ready_list))
            {
              struct thread *highest = list_entry (list_front (&ready_list),
                                                    struct thread, elem);
              if (highest->priority > t->priority)
                intr_yield_on_return ();
            }
        }

      /* Update load_avg and recent_cpu every second (TIMER_FREQ ticks). */
      mlfqs_recent_cpu_update_counter++;
      if (mlfqs_recent_cpu_update_counter >= TIMER_FREQ)
        {
          mlfqs_recent_cpu_update_counter = 0;
          thread_mlfqs_update_load_avg ();
          thread_mlfqs_update_recent_cpu ();
        }
    }
  else
    {
#ifndef USERPROG
      /* Priority aging: increase priority of all threads in ready_list. */
      if (thread_prior_aging)
        thread_aging ();
#endif
    }
}

/* Prints thread statistics. */
void
thread_print_stats (void) 
{
  printf ("Thread: %lld idle ticks, %lld kernel ticks, %lld user ticks\n",
          idle_ticks, kernel_ticks, user_ticks);
}

/* Creates a new kernel thread named NAME with the given initial
   PRIORITY, which executes FUNCTION passing AUX as the argument,
   and adds it to the ready queue.  Returns the thread identifier
   for the new thread, or TID_ERROR if creation fails.

   If thread_start() has been called, then the new thread may be
   scheduled before thread_create() returns.  It could even exit
   before thread_create() returns.  Contrariwise, the original
   thread may run for any amount of time before the new thread is
   scheduled.  Use a semaphore or some other form of
   synchronization if you need to ensure ordering.

   The code provided sets the new thread's `priority' member to
   PRIORITY, but no actual priority scheduling is implemented.
   Priority scheduling is the goal of Problem 1-3. */
tid_t
thread_create (const char *name, int priority,
               thread_func *function, void *aux) 
{
  struct thread *t;
  struct kernel_thread_frame *kf;
  struct switch_entry_frame *ef;
  struct switch_threads_frame *sf;
  tid_t tid;

  ASSERT (function != NULL);

  /* Allocate thread. */
  t = palloc_get_page (PAL_ZERO);
  if (t == NULL)
    return TID_ERROR;

  /* Initialize thread. */
  init_thread (t, name, priority);
  tid = t->tid = allocate_tid ();

  /* Inherit nice and recent_cpu from parent thread in MLFQS mode. */
  if (thread_mlfqs)
    {
      struct thread *cur = thread_current ();
      t->nice = cur->nice;
      t->recent_cpu = cur->recent_cpu;
      /* Calculate initial priority. */
      t->priority = PRI_MAX - FP_FP_TO_INT (FP_DIV_INT (t->recent_cpu, 4)) - t->nice * 2;
      if (t->priority < PRI_MIN)
        t->priority = PRI_MIN;
      if (t->priority > PRI_MAX)
        t->priority = PRI_MAX;
    }

  /* Stack frame for kernel_thread(). */
  kf = alloc_frame (t, sizeof *kf);
  kf->eip = NULL;
  kf->function = function;
  kf->aux = aux;

  /* Stack frame for switch_entry(). */
  ef = alloc_frame (t, sizeof *ef);
  ef->eip = (void (*) (void)) kernel_thread;

  /* Stack frame for switch_threads(). */
  sf = alloc_frame (t, sizeof *sf);
  sf->eip = switch_entry;
  sf->ebp = 0;

  /* Add to run queue. */
  thread_unblock (t);

  /* Preempt if the new thread has higher priority.
     Only preempt if interrupts are enabled to avoid issues during
     critical sections like printf. */
  if (!thread_mlfqs && intr_get_level () == INTR_ON &&
      t->priority > thread_current ()->priority)
    thread_yield ();

  return tid;
}

/* Puts the current thread to sleep.  It will not be scheduled
   again until awoken by thread_unblock().

   This function must be called with interrupts turned off.  It
   is usually a better idea to use one of the synchronization
   primitives in synch.h. */
void
thread_block (void) 
{
  ASSERT (!intr_context ());
  ASSERT (intr_get_level () == INTR_OFF);

  thread_current ()->status = THREAD_BLOCKED;
  schedule ();
}

/* Transitions a blocked thread T to the ready-to-run state.
   This is an error if T is not blocked.  (Use thread_yield() to
   make the running thread ready.)

   This function does not preempt the running thread.  This can
   be important: if the caller had disabled interrupts itself,
   it may expect that it can atomically unblock a thread and
   update other data. */
void
thread_unblock (struct thread *t) 
{
  enum intr_level old_level;
  struct thread *cur;

  ASSERT (is_thread (t));

  old_level = intr_disable ();
  ASSERT (t->status == THREAD_BLOCKED);
  
  if (thread_mlfqs)
    {
      /* In MLFQS mode, recalculate priority before inserting. */
      thread_mlfqs_recalculate_priority ();
    }
  
  list_insert_ordered (&ready_list, &t->elem, thread_priority_less, NULL);
  t->status = THREAD_READY;
  intr_set_level (old_level);
}

/* Returns the name of the running thread. */
const char *
thread_name (void) 
{
  return thread_current ()->name;
}

/* Returns the running thread.
   This is running_thread() plus a couple of sanity checks.
   See the big comment at the top of thread.h for details. */
struct thread *
thread_current (void) 
{
  struct thread *t = running_thread ();
  
  /* Make sure T is really a thread.
     If either of these assertions fire, then your thread may
     have overflowed its stack.  Each thread has less than 4 kB
     of stack, so a few big automatic arrays or moderate
     recursion can cause stack overflow. */
  ASSERT (is_thread (t));
  ASSERT (t->status == THREAD_RUNNING);

  return t;
}

/* Returns the running thread's tid. */
tid_t
thread_tid (void) 
{
  return thread_current ()->tid;
}

/* Deschedules the current thread and destroys it.  Never
   returns to the caller. */
void
thread_exit (void) 
{
  ASSERT (!intr_context ());

#ifdef USERPROG
  process_exit ();
#endif

  /* Remove thread from all threads list, set our status to dying,
     and schedule another process.  That process will destroy us
     when it calls thread_schedule_tail(). */
  intr_disable ();
  list_remove (&thread_current()->allelem);
  thread_current ()->status = THREAD_DYING;
  schedule ();
  NOT_REACHED ();
}

/* Yields the CPU.  The current thread is not put to sleep and
   may be scheduled again immediately at the scheduler's whim. */
void
thread_yield (void) 
{
  struct thread *cur = thread_current ();
  enum intr_level old_level;
  
  ASSERT (!intr_context ());

  old_level = intr_disable ();
  if (cur != idle_thread)
    {
      if (thread_mlfqs)
        {
          /* In MLFQS mode, recalculate priority before inserting. */
          thread_mlfqs_recalculate_priority ();
        }
      list_insert_ordered (&ready_list, &cur->elem, thread_priority_less, NULL);
    }
  cur->status = THREAD_READY;
  schedule ();
  intr_set_level (old_level);
}

/* Invoke function 'func' on all threads, passing along 'aux'.
   This function must be called with interrupts off. */
void
thread_foreach (thread_action_func *func, void *aux)
{
  struct list_elem *e;

  ASSERT (intr_get_level () == INTR_OFF);

  for (e = list_begin (&all_list); e != list_end (&all_list);
       e = list_next (e))
    {
      struct thread *t = list_entry (e, struct thread, allelem);
      func (t, aux);
    }
}

/* Sets the current thread's priority to NEW_PRIORITY. */
void
thread_set_priority (int new_priority) 
{
  struct thread *cur = thread_current ();
  enum intr_level old_level;
  bool should_yield = false;

  /* In MLFQS mode, priority is calculated automatically. */
  if (thread_mlfqs)
    return;

  old_level = intr_disable ();
  
  if (cur->priority != new_priority)
    {
      int old_priority = cur->priority;
      cur->priority = new_priority;
      
      /* If thread is in ready_list, reorder it. */
      if (cur->status == THREAD_READY)
        {
          list_remove (&cur->elem);
          list_insert_ordered (&ready_list, &cur->elem, thread_priority_less, NULL);
        }
      
      /* If priority decreased, check if we should yield. */
      if (new_priority < old_priority && !list_empty (&ready_list))
        {
          struct thread *highest = list_entry (list_front (&ready_list),
                                                struct thread, elem);
          if (highest->priority > new_priority)
            should_yield = true;
        }
    }
  
  intr_set_level (old_level);
  
  if (should_yield)
    thread_yield ();
}

/* Returns the current thread's priority. */
int
thread_get_priority (void) 
{
  return thread_current ()->priority;
}

/* Sets the current thread's nice value to NICE. */
void
thread_set_nice (int nice) 
{
  struct thread *cur = thread_current ();
  enum intr_level old_level;

  if (!thread_mlfqs)
    return;

  old_level = intr_disable ();
  
  if (nice < -20)
    nice = -20;
  if (nice > 20)
    nice = 20;
  
  cur->nice = nice;
  thread_mlfqs_recalculate_priority ();
  
  /* Check if we should yield after priority change. */
  if (!list_empty (&ready_list))
    {
      struct thread *highest = list_entry (list_front (&ready_list),
                                            struct thread, elem);
      if (highest->priority > cur->priority)
        {
          intr_set_level (old_level);
          thread_yield ();
          return;
        }
    }
  
  intr_set_level (old_level);
}

/* Returns the current thread's nice value. */
int
thread_get_nice (void) 
{
  if (!thread_mlfqs)
    return 0;
  return thread_current ()->nice;
}

/* Returns 100 times the system load average. */
int
thread_get_load_avg (void) 
{
  if (!thread_mlfqs)
    return 0;
  return FP_FP_TO_INT_ROUND (FP_MUL_INT (load_avg, 100));
}

/* Returns 100 times the current thread's recent_cpu value. */
int
thread_get_recent_cpu (void) 
{
  if (!thread_mlfqs)
    return 0;
  return FP_FP_TO_INT_ROUND (FP_MUL_INT (thread_current ()->recent_cpu, 100));
}

/* Idle thread.  Executes when no other thread is ready to run.

   The idle thread is initially put on the ready list by
   thread_start().  It will be scheduled once initially, at which
   point it initializes idle_thread, "up"s the semaphore passed
   to it to enable thread_start() to continue, and immediately
   blocks.  After that, the idle thread never appears in the
   ready list.  It is returned by next_thread_to_run() as a
   special case when the ready list is empty. */
static void
idle (void *idle_started_ UNUSED) 
{
  struct semaphore *idle_started = idle_started_;
  idle_thread = thread_current ();
  sema_up (idle_started);

  for (;;) 
    {
      /* Let someone else run. */
      intr_disable ();
      thread_block ();

      /* Re-enable interrupts and wait for the next one.

         The `sti' instruction disables interrupts until the
         completion of the next instruction, so these two
         instructions are executed atomically.  This atomicity is
         important; otherwise, an interrupt could be handled
         between re-enabling interrupts and waiting for the next
         one to occur, wasting as much as one clock tick worth of
         time.

         See [IA32-v2a] "HLT", [IA32-v2b] "STI", and [IA32-v3a]
         7.11.1 "HLT Instruction". */
      asm volatile ("sti; hlt" : : : "memory");
    }
}

/* Function used as the basis for a kernel thread. */
static void
kernel_thread (thread_func *function, void *aux) 
{
  ASSERT (function != NULL);

  intr_enable ();       /* The scheduler runs with interrupts off. */
  function (aux);       /* Execute the thread function. */
  thread_exit ();       /* If function() returns, kill the thread. */
}

/* Returns the running thread. */
struct thread *
running_thread (void) 
{
  uint32_t *esp;

  /* Copy the CPU's stack pointer into `esp', and then round that
     down to the start of a page.  Because `struct thread' is
     always at the beginning of a page and the stack pointer is
     somewhere in the middle, this locates the curent thread. */
  asm ("mov %%esp, %0" : "=g" (esp));
  return pg_round_down (esp);
}

/* Returns true if T appears to point to a valid thread. */
static bool
is_thread (struct thread *t)
{
  return t != NULL && t->magic == THREAD_MAGIC;
}

/* Does basic initialization of T as a blocked thread named
   NAME. */
static void
init_thread (struct thread *t, const char *name, int priority)
{
  enum intr_level old_level;

  ASSERT (t != NULL);
  ASSERT (PRI_MIN <= priority && priority <= PRI_MAX);
  ASSERT (name != NULL);

  memset (t, 0, sizeof *t);
  t->status = THREAD_BLOCKED;
  strlcpy (t->name, name, sizeof t->name);
  t->stack = (uint8_t *) t + PGSIZE;
  t->priority = priority;
  t->magic = THREAD_MAGIC;
  t->nice = 0;
  t->recent_cpu = 0;

#if defined(USERPROG) || defined(VM)
  t->parent = NULL;
  list_init (&t->children);
  t->child_status = NULL;
#endif

#ifdef VM
  list_init (&t->mmap_list);
  t->next_mapid = 0;
#endif

  old_level = intr_disable ();
  list_push_back (&all_list, &t->allelem);
  intr_set_level (old_level);
}

/* Allocates a SIZE-byte frame at the top of thread T's stack and
   returns a pointer to the frame's base. */
static void *
alloc_frame (struct thread *t, size_t size) 
{
  /* Stack data is always allocated in word-size units. */
  ASSERT (is_thread (t));
  ASSERT (size % sizeof (uint32_t) == 0);

  t->stack -= size;
  return t->stack;
}

/* Chooses and returns the next thread to be scheduled.  Should
   return a thread from the run queue, unless the run queue is
   empty.  (If the running thread can continue running, then it
   will be in the run queue.)  If the run queue is empty, return
   idle_thread. */
static struct thread *
next_thread_to_run (void) 
{
  if (list_empty (&ready_list))
    return idle_thread;
  else
    return list_entry (list_pop_front (&ready_list), struct thread, elem);
}

/* Completes a thread switch by activating the new thread's page
   tables, and, if the previous thread is dying, destroying it.

   At this function's invocation, we just switched from thread
   PREV, the new thread is already running, and interrupts are
   still disabled.  This function is normally invoked by
   thread_schedule() as its final action before returning, but
   the first time a thread is scheduled it is called by
   switch_entry() (see switch.S).

   It's not safe to call printf() until the thread switch is
   complete.  In practice that means that printf()s should be
   added at the end of the function.

   After this function and its caller returns, the thread switch
   is complete. */
void
thread_schedule_tail (struct thread *prev)
{
  struct thread *cur = running_thread ();
  
  ASSERT (intr_get_level () == INTR_OFF);

  /* Mark us as running. */
  cur->status = THREAD_RUNNING;

  /* Start new time slice. */
  thread_ticks = 0;

#ifdef USERPROG
  /* Activate the new address space. */
  process_activate ();
#endif

  /* If the thread we switched from is dying, destroy its struct
     thread.  This must happen late so that thread_exit() doesn't
     pull out the rug under itself.  (We don't free
     initial_thread because its memory was not obtained via
     palloc().) */
  if (prev != NULL && prev->status == THREAD_DYING && prev != initial_thread) 
    {
      ASSERT (prev != cur);
      palloc_free_page (prev);
    }
}

/* Schedules a new process.  At entry, interrupts must be off and
   the running process's state must have been changed from
   running to some other state.  This function finds another
   thread to run and switches to it.

   It's not safe to call printf() until thread_schedule_tail()
   has completed. */
static void
schedule (void) 
{
  struct thread *cur = running_thread ();
  struct thread *next = next_thread_to_run ();
  struct thread *prev = NULL;

  ASSERT (intr_get_level () == INTR_OFF);
  ASSERT (cur->status != THREAD_RUNNING);
  ASSERT (is_thread (next));

  if (cur != next)
    prev = switch_threads (cur, next);
  thread_schedule_tail (prev);
}

/* Returns a tid to use for a new thread. */
static tid_t
allocate_tid (void) 
{
  static tid_t next_tid = 1;
  tid_t tid;

  lock_acquire (&tid_lock);
  tid = next_tid++;
  lock_release (&tid_lock);

  return tid;
}

/* Comparison function for ready_list. Returns true if thread A has
   lower priority than thread B (i.e., A should come after B in the list). */
static bool
thread_priority_less (const struct list_elem *a,
                      const struct list_elem *b,
                      void *aux UNUSED)
{
  struct thread *ta = list_entry (a, struct thread, elem);
  struct thread *tb = list_entry (b, struct thread, elem);
  return ta->priority > tb->priority;  /* Higher priority comes first */
}

/* Recalculates priority for all threads in MLFQS mode. */
static void
thread_mlfqs_recalculate_priority (void)
{
  struct list_elem *e;
  struct list ready_threads;

  /* Collect ready threads. */
  list_init (&ready_threads);
  for (e = list_begin (&ready_list); e != list_end (&ready_list);)
    {
      struct thread *t = list_entry (e, struct thread, elem);
      e = list_next (e);
      list_remove (&t->elem);
      list_push_back (&ready_threads, &t->elem);
    }

  /* Recalculate priorities for all threads. */
  for (e = list_begin (&all_list); e != list_end (&all_list);
       e = list_next (e))
    {
      struct thread *t = list_entry (e, struct thread, allelem);
      if (t != idle_thread)
        {
          int new_priority = PRI_MAX - FP_FP_TO_INT (FP_DIV_INT (t->recent_cpu, 4)) - t->nice * 2;
          if (new_priority < PRI_MIN)
            new_priority = PRI_MIN;
          if (new_priority > PRI_MAX)
            new_priority = PRI_MAX;
          t->priority = new_priority;
        }
    }

  /* Reinsert ready threads in priority order. */
  while (!list_empty (&ready_threads))
    {
      struct thread *t = list_entry (list_pop_front (&ready_threads),
                                      struct thread, elem);
      list_insert_ordered (&ready_list, &t->elem, thread_priority_less, NULL);
    }
}

/* Updates load_avg in MLFQS mode. */
static void
thread_mlfqs_update_load_avg (void)
{
  int ready_threads = 0;
  struct list_elem *e;
  struct thread *cur = thread_current ();

  /* Count ready threads (excluding idle). */
  for (e = list_begin (&ready_list); e != list_end (&ready_list);
       e = list_next (e))
    ready_threads++;
  
  /* Add current thread if it's not idle. */
  if (cur != idle_thread)
    ready_threads++;

  /* load_avg = (59/60) * load_avg + (1/60) * ready_threads */
  load_avg = FP_ADD (FP_DIV_INT (FP_MUL_INT (load_avg, 59), 60),
                     FP_DIV_INT (FP_INT_TO_FP (ready_threads), 60));
}

/* Updates recent_cpu for all threads in MLFQS mode. */
static void
thread_mlfqs_update_recent_cpu (void)
{
  struct list_elem *e;

  for (e = list_begin (&all_list); e != list_end (&all_list);
       e = list_next (e))
    {
      struct thread *t = list_entry (e, struct thread, allelem);
      if (t != idle_thread)
        {
          /* recent_cpu = (2*load_avg)/(2*load_avg + 1) * recent_cpu + nice */
          int numerator = FP_MUL_INT (load_avg, 2);
          int denominator = FP_ADD_INT (numerator, 1);
          t->recent_cpu = FP_ADD (FP_DIV (FP_MUL (numerator, t->recent_cpu),
                                          denominator),
                                  FP_INT_TO_FP (t->nice));
        }
    }
}

#ifndef USERPROG
/* Increases priority of all threads in ready_list for priority aging. */
static void
thread_aging (void)
{
  struct list_elem *e;

  for (e = list_begin (&ready_list); e != list_end (&ready_list);
       e = list_next (e))
    {
      struct thread *ready_t = list_entry (e, struct thread, elem);
      if (ready_t->priority < PRI_MAX)
        ready_t->priority++;
    }
}
#endif

/* Offset of `stack' member within `struct thread'.
   Used by switch.S, which can't figure it out on its own. */
uint32_t thread_stack_ofs = offsetof (struct thread, stack);
