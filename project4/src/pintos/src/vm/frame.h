#ifndef VM_FRAME_H
#define VM_FRAME_H

#include <list.h>
#include <stdbool.h>
#include "threads/palloc.h"

/* Forward declaration */
struct spt_entry;

/* Frame table entry */
struct frame_entry
  {
    void *kpage;              /* Kernel virtual address (physical frame) */
    struct thread *owner;     /* Owning thread */
    struct spt_entry *spte;   /* Corresponding SPT entry */
    bool pinned;              /* Pinned flag (cannot be evicted) */
    struct list_elem elem;    /* Frame table list element */
  };

/* Frame table management functions */
void frame_init (void);
void *frame_alloc (enum palloc_flags flags, struct spt_entry *spte);
void frame_free (void *kpage);
void frame_pin (void *kpage);
void frame_unpin (void *kpage);

#endif /* vm/frame.h */

