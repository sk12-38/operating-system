#include "vm/frame.h"
#include <debug.h>
#include <list.h>
#include <stdint.h>
#include <string.h>
#include "threads/thread.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "filesys/file.h"
#include "vm/page.h"
#include "vm/swap.h"

extern struct lock filesys_lock;

/* Frame table */
static struct list frame_table;
static struct lock frame_lock;
static struct list_elem *clock_hand;

/* Initialize frame table */
void
frame_init (void)
{
  list_init (&frame_table);
  lock_init (&frame_lock);
  clock_hand = NULL;
}

/* Find frame entry by kernel page address */
static struct frame_entry *
frame_lookup (void *kpage)
{
  struct list_elem *e;
  
  for (e = list_begin (&frame_table); e != list_end (&frame_table);
       e = list_next (e))
    {
      struct frame_entry *fe = list_entry (e, struct frame_entry, elem);
      if (fe->kpage == kpage)
        return fe;
    }
  return NULL;
}

/* Evict a frame using Clock (Second Chance) algorithm */
static void *
frame_evict (void)
{
  struct frame_entry *victim = NULL;
  size_t iterations = 0;
  size_t frame_count = list_size (&frame_table);
  
  /* If no frames, cannot evict */
  if (frame_count == 0)
    return NULL;
  
  /* Initialize clock hand if needed */
  if (clock_hand == NULL || clock_hand == list_end (&frame_table))
    clock_hand = list_begin (&frame_table);
  
  /* Find victim using Clock algorithm */
  while (victim == NULL && iterations < frame_count * 2)
    {
      struct frame_entry *fe = list_entry (clock_hand, struct frame_entry, elem);
      
      /* Skip pinned frames */
      if (fe->pinned)
        {
          clock_hand = list_next (clock_hand);
          if (clock_hand == list_end (&frame_table))
            clock_hand = list_begin (&frame_table);
          iterations++;
          continue;
        }
      
      /* Check if owner's pagedir is still valid */
      if (fe->owner->pagedir == NULL || fe->spte == NULL || !fe->spte->is_loaded)
        {
          /* Owner process has exited or page is invalid - evict immediately */
          victim = fe;
          break;
        }
      
      /* Check accessed bit */
      if (pagedir_is_accessed (fe->owner->pagedir, fe->spte->vaddr))
        {
          /* Second chance: clear accessed bit */
          pagedir_set_accessed (fe->owner->pagedir, fe->spte->vaddr, false);
        }
      else
        {
          /* Found victim */
          victim = fe;
          break;
        }
      
      /* Move clock hand */
      clock_hand = list_next (clock_hand);
      if (clock_hand == list_end (&frame_table))
        clock_hand = list_begin (&frame_table);
      
      iterations++;
    }
  
  /* If all frames are pinned, fail */
  if (victim == NULL)
    return NULL;
  
  /* Evict the victim frame */
  if (victim->spte == NULL || victim->owner->pagedir == NULL)
    {
      /* Owner process has exited - just free the frame */
      list_remove (&victim->elem);
      void *kpage = victim->kpage;
      free (victim);
      return kpage;
    }
  
  ASSERT (victim->spte->is_loaded);
  
  /* Check if page is dirty and needs to be written */
  bool is_dirty = pagedir_is_dirty (victim->owner->pagedir, victim->spte->vaddr);
  
  if (victim->spte->type == PAGE_MMAP)
    {
      /* Write back to file if dirty */
      if (is_dirty)
        {
          lock_acquire (&filesys_lock);
          /* Write only the bytes that were actually read from file (read_bytes) */
          file_write_at (victim->spte->file, victim->kpage,
                        victim->spte->read_bytes, victim->spte->file_offset);
          lock_release (&filesys_lock);
        }
    }
    else if (victim->spte->type == PAGE_EXECUTABLE)
    {
      /* Executable pages: swap out if dirty, otherwise just discard */
      if (is_dirty)
        {
          size_t swap_slot = swap_out (victim->kpage);
          if (swap_slot != SIZE_MAX)
            {
              victim->spte->swap_slot = swap_slot;
              victim->spte->type = PAGE_SWAP;
            }
          /* If swap fails, we still evict the page (it can be reloaded from file) */
        }
    }
  else
    {
      /* Stack pages or already swapped: always swap out */
      size_t swap_slot = swap_out (victim->kpage);
      if (swap_slot != SIZE_MAX)
        {
          victim->spte->swap_slot = swap_slot;
          victim->spte->type = PAGE_SWAP;  /* Change type to PAGE_SWAP */
        }
      /* If swap fails, we still evict the page */
    }
  
  /* Clear page table entry */
  pagedir_clear_page (victim->owner->pagedir, victim->spte->vaddr);
  victim->spte->is_loaded = false;
  
  /* Remove from frame table */
  list_remove (&victim->elem);
  
  /* Move clock hand */
  if (clock_hand == &victim->elem)
    {
      clock_hand = list_begin (&frame_table);
      if (clock_hand == list_end (&frame_table))
        clock_hand = NULL;
    }
  
  void *kpage = victim->kpage;
  free (victim);
  
  return kpage;
}

/* Allocate a frame */
void *
frame_alloc (enum palloc_flags flags, struct spt_entry *spte)
{
  ASSERT (flags & PAL_USER);
  
  lock_acquire (&frame_lock);
  
  /* Try to allocate a page */
  void *kpage = palloc_get_page (flags);
  
  /* If allocation failed, evict a frame */
  if (kpage == NULL)
    {
      void *evicted_kpage = frame_evict ();
      if (evicted_kpage == NULL)
        {
          lock_release (&frame_lock);
          return NULL;
        }
      /* Free the evicted page and allocate a new one */
      /* This ensures palloc bitmap stays consistent */
      palloc_free_page (evicted_kpage);
      kpage = palloc_get_page (flags);
      if (kpage == NULL)
        {
          lock_release (&frame_lock);
          return NULL;
        }
    }
  
  /* Create frame entry */
  struct frame_entry *fe = malloc (sizeof (struct frame_entry));
  if (fe == NULL)
    {
      palloc_free_page (kpage);
      lock_release (&frame_lock);
      return NULL;
    }
  
  fe->kpage = kpage;
  fe->owner = thread_current ();
  fe->spte = spte;
  fe->pinned = false;
  
  /* Add to frame table */
  list_push_back (&frame_table, &fe->elem);
  
  lock_release (&frame_lock);
  return kpage;
}

/* Free a frame */
void
frame_free (void *kpage)
{
  if (kpage == NULL)
    return;
  
  lock_acquire (&frame_lock);
  
  struct frame_entry *fe = frame_lookup (kpage);
  if (fe != NULL)
    {
      /* Update clock hand if pointing to this frame */
      if (clock_hand == &fe->elem)
        {
          clock_hand = list_next (clock_hand);
          if (clock_hand == list_end (&frame_table))
            clock_hand = list_begin (&frame_table);
          if (list_size (&frame_table) == 1)
            clock_hand = NULL;
        }
      
      list_remove (&fe->elem);
      free (fe);
    }
  
  /* Free the physical page */
  palloc_free_page (kpage);
  
  lock_release (&frame_lock);
}

/* Pin a frame (prevent eviction) */
void
frame_pin (void *kpage)
{
  lock_acquire (&frame_lock);
  
  struct frame_entry *fe = frame_lookup (kpage);
  if (fe != NULL)
    fe->pinned = true;
  
  lock_release (&frame_lock);
}

/* Unpin a frame (allow eviction) */
void
frame_unpin (void *kpage)
{
  lock_acquire (&frame_lock);
  
  struct frame_entry *fe = frame_lookup (kpage);
  if (fe != NULL)
    fe->pinned = false;
  
  lock_release (&frame_lock);
}

