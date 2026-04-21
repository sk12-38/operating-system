#ifndef THREADS_THREAD_H
#define THREADS_THREAD_H

#include <debug.h>
#include <list.h>
#include <hash.h>
#include <stdint.h>
#include "threads/synch.h"

/* States in a thread's life cycle. */
enum thread_status
  {
    THREAD_RUNNING,     /* Running thread. */
    THREAD_READY,       /* Not running but ready to run. */
    THREAD_BLOCKED,     /* Waiting for an event to trigger. */
    THREAD_DYING        /* About to be destroyed. */
  };

/* Thread identifier type.
   You can redefine this to whatever type you like. */
typedef int tid_t;
#define TID_ERROR ((tid_t) -1)          /* Error value for tid_t. */

/* Thread priorities. */
#define PRI_MIN 0                       /* Lowest priority. */
#define PRI_DEFAULT 31                  /* Default priority. */
#define PRI_MAX 63                      /* Highest priority. */

/* A kernel thread or user process.

   Each thread structure is stored in its own 4 kB page.  The
   thread structure itself sits at the very bottom of the page
   (at offset 0).  The rest of the page is reserved for the
   thread's kernel stack, which grows downward from the top of
   the page (at offset 4 kB).  Here's an illustration:

        4 kB +---------------------------------+
             |          kernel stack           |
             |                |                |
             |                |                |
             |                V                |
             |         grows downward          |
             |                                 |
             |                                 |
             |                                 |
             |                                 |
             |                                 |
             |                                 |
             |                                 |
             |                                 |
             +---------------------------------+
             |              magic              |
             |                :                |
             |                :                |
             |               name              |
             |              status             |
        0 kB +---------------------------------+

   The upshot of this is twofold:

      1. First, `struct thread' must not be allowed to grow too
         big.  If it does, then there will not be enough room for
         the kernel stack.  Our base `struct thread' is only a
         few bytes in size.  It probably should stay well under 1
         kB.

      2. Second, kernel stacks must not be allowed to grow too
         large.  If a stack overflows, it will corrupt the thread
         state.  Thus, kernel functions should not allocate large
         structures or arrays as non-static local variables.  Use
         dynamic allocation with malloc() or palloc_get_page()
         instead.

   The first symptom of either of these problems will probably be
   an assertion failure in thread_current(), which checks that
   the `magic' member of the running thread's `struct thread' is
   set to THREAD_MAGIC.  Stack overflow will normally change this
   value, triggering the assertion. */
/* The `elem' member has a dual purpose.  It can be an element in
   the run queue (thread.c), or it can be an element in a
   semaphore wait list (synch.c).  It can be used these two ways
   only because they are mutually exclusive: only a thread in the
   ready state is on the run queue, whereas only a thread in the
   blocked state is on a semaphore wait list. */

#if defined(USERPROG) || defined(VM)
struct file;             /* forward decl: avoid including filesys/file.h */
#define FD_TABLE_MAX 128
#define STDIN_FILENO  0
#define STDOUT_FILENO 1

/* 자식 프로세스 상태 추적을 위한 구조체 */
struct child_status
  {
    tid_t tid;                      /* 자식의 thread ID */
    bool load_done;                 /* 로드 완료 여부 */
    bool load_success;              /* 로드 성공 여부 */
    int exit_status;                /* 자식의 종료 상태 */
    bool exited;                    /* 자식이 종료되었는지 여부 */
    bool waited;                    /* wait()이 호출되었는지 여부 */
    struct semaphore load_sema;     /* 로드 동기화용 세마포어 */
    struct semaphore wait_sema;     /* wait 동기화용 세마포어 */
    struct list_elem elem;          /* children 리스트의 원소 */
  };
#endif

struct thread
  {
    /* Owned by thread.c. */
    tid_t tid;                          /* Thread identifier. */
    enum thread_status status;          /* Thread state. */
    char name[16];                      /* Name (for debugging purposes). */
    uint8_t *stack;                     /* Saved stack pointer. */
    int priority;                       /* Priority. */
    struct list_elem allelem;           /* List element for all threads list. */

    /* Shared between thread.c and synch.c. */
    struct list_elem elem;              /* List element. */

    /* Used for alarm clock. */
    int64_t wake_tick;                  /* Tick when thread should wake up. */

    /* Used for MLFQS scheduler. */
    int nice;                           /* Nice value (-20 to 20). */
    int recent_cpu;                     /* Recent CPU usage (fixed-point). */

#if defined(USERPROG) || defined(VM)
    /* Owned by userprog/process.c. */
    uint32_t *pagedir;                  /* Page directory. */
    struct thread *parent;              /* 부모 스레드 포인터 */
    struct list children;               /* 자식 프로세스 상태 리스트 */
    struct child_status *child_status;  /* 부모가 보는 나의 상태 노드 */
    
    /* Owned by userprog/syscall.c. */
    struct file *fd_table[FD_TABLE_MAX];/* File descriptor table. */
    int next_fd;                        /* Next available fd. */
    struct file *exec_file;             /* Executable file (write-protected). */
    int exit_status;                    /* Exit status for parent. */
#endif
    
#ifdef VM
    /* Owned by vm/page.c. */
    struct hash spt;                    /* Supplemental page table. */
    
    /* Owned by vm/mmap (syscall.c). */
    struct list mmap_list;              /* Memory-mapped files. */
    int next_mapid;                     /* Next mmap ID. */
#endif

    /* Owned by thread.c. */
    unsigned magic;                     /* Detects stack overflow. */
  };

/* If false (default), use round-robin scheduler.
   If true, use multi-level feedback queue scheduler.
   Controlled by kernel command-line option "-o mlfqs". */
extern bool thread_mlfqs;

#ifndef USERPROG
/* If true, enable priority aging.
   Controlled by kernel command-line option "-aging". */
extern bool thread_prior_aging;
#endif

void thread_init (void);
void thread_start (void);

void thread_tick (void);
void thread_print_stats (void);

typedef void thread_func (void *aux);
tid_t thread_create (const char *name, int priority, thread_func *, void *);

void thread_block (void);
void thread_unblock (struct thread *);

struct thread *thread_current (void);
tid_t thread_tid (void);
const char *thread_name (void);

void thread_exit (void) NO_RETURN;
void thread_yield (void);

/* Performs some operation on thread t, given auxiliary data AUX. */
typedef void thread_action_func (struct thread *t, void *aux);
void thread_foreach (thread_action_func *, void *);

int thread_get_priority (void);
void thread_set_priority (int);

int thread_get_nice (void);
void thread_set_nice (int);
int thread_get_recent_cpu (void);
int thread_get_load_avg (void);

#endif /* threads/thread.h */
