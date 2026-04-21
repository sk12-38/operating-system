#include "vm/page.h"
#include <debug.h>
#include <string.h>
#include <stddef.h>
#include "threads/thread.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "filesys/file.h"
#include "vm/frame.h"
#include "vm/swap.h"

/* Hash function for SPT */
static unsigned
spt_hash_func (const struct hash_elem *e, void *aux UNUSED)
{
  const struct spt_entry *spte = hash_entry (e, struct spt_entry, elem);
  return hash_bytes (&spte->vaddr, sizeof spte->vaddr);
}

/* Comparison function for SPT */
static bool
spt_less_func (const struct hash_elem *a, const struct hash_elem *b,
               void *aux UNUSED)
{
  const struct spt_entry *spte_a = hash_entry (a, struct spt_entry, elem);
  const struct spt_entry *spte_b = hash_entry (b, struct spt_entry, elem);
  return spte_a->vaddr < spte_b->vaddr;
}

/* Destructor function for SPT entry */
static void
spt_destroy_func (struct hash_elem *e, void *aux UNUSED)
{
  struct spt_entry *spte = hash_entry (e, struct spt_entry, elem);
  struct thread *t = thread_current ();
  
  /* Skip cleanup if pagedir is NULL (process already exited) */
  if (t->pagedir == NULL)
    {
      free (spte);
      return;
    }
  
  if (spte->is_loaded)
    {
      /* Get kernel page address and free frame */
      void *kpage = pagedir_get_page (t->pagedir, spte->vaddr);
      if (kpage != NULL)
        {
          /* Clear page table entry BEFORE freeing frame to prevent pagedir_destroy from freeing it again */
          pagedir_clear_page (t->pagedir, spte->vaddr);
          frame_free (kpage);
        }
    }
  
  /* Free swap slot if page was swapped out */
  /* Check both type and swap_slot to ensure it's actually swapped */
  if (spte->type == PAGE_SWAP && spte->swap_slot != 0 && spte->swap_slot != SIZE_MAX)
    {
      swap_free (spte->swap_slot);
    }
  
  free (spte);
}

/* Initialize supplemental page table */
bool
spt_init (struct hash *spt)
{
  return hash_init (spt, spt_hash_func, spt_less_func, NULL);
}

/* Destroy supplemental page table */
void
spt_destroy (struct hash *spt)
{
  hash_destroy (spt, spt_destroy_func);
}

/* Create and insert SPT entry */
struct spt_entry *
spt_create_entry (struct hash *spt, void *vaddr, enum page_type type,
                  bool writable, struct file *file, off_t file_offset,
                  uint32_t read_bytes, uint32_t zero_bytes)
{
  struct spt_entry *spte = malloc (sizeof (struct spt_entry));
  if (spte == NULL)
    return NULL;
  
  spte->vaddr = vaddr;
  spte->type = type;
  spte->is_loaded = false;
  spte->writable = writable;
  spte->file = file;
  spte->file_offset = file_offset;
  spte->read_bytes = read_bytes;
  spte->zero_bytes = zero_bytes;
  spte->swap_slot = 0;
  
  /* Insert into hash table */
  struct hash_elem *result = hash_insert (spt, &spte->elem);
  if (result != NULL)
    {
      /* Entry already exists */
      free (spte);
      return NULL;
    }
  
  return spte;
}

/* Look up SPT entry by virtual address */
struct spt_entry *
spt_lookup (struct hash *spt, void *vaddr)
{
  struct spt_entry spte;
  struct hash_elem *e;
  
  spte.vaddr = vaddr;
  e = hash_find (spt, &spte.elem);
  return e != NULL ? hash_entry (e, struct spt_entry, elem) : NULL;
}

/* Load page into memory */
bool
spt_load_page (struct spt_entry *spte)
{
  ASSERT (spte != NULL);
  
  /* Get current thread */
  struct thread *t = thread_current ();
  
  /* Check if page is already loaded and mapped */
  if (spte->is_loaded)
    {
      /* Verify page is actually mapped in page table */
      void *kpage = pagedir_get_page (t->pagedir, spte->vaddr);
      if (kpage != NULL)
        {
          /* Page is loaded and mapped - return success */
          return true;
        }
      else
        {
          /* Page is marked as loaded but not mapped - reload it */
          spte->is_loaded = false;
        }
    }
  
  /* Allocate frame */
  void *kpage = frame_alloc (PAL_USER, spte);
  if (kpage == NULL)
    {
      return false;
    }
  
  /* Load page content based on type */
  if (spte->type == PAGE_SWAP)
    {
      /* Swap in from disk */
      swap_in (spte->swap_slot, kpage);
      spte->swap_slot = SIZE_MAX;  /* Clear swap slot after swap in */
      /* Restore original type based on vaddr */
      if (spte->vaddr >= (void *) 0xbffff000 && spte->vaddr < (void *) 0xc0000000)
        spte->type = PAGE_STACK;
      else if (spte->file != NULL)
        spte->type = PAGE_EXECUTABLE;
      else
        spte->type = PAGE_EXECUTABLE;  /* Default for non-stack pages */
    }
  else if (spte->file != NULL)
    {
      /* Read from file (PAGE_EXECUTABLE or PAGE_MMAP) */
      if (spte->read_bytes > 0)
        {
          off_t bytes_read = file_read_at (spte->file, kpage, spte->read_bytes,
                                            spte->file_offset);
          if (bytes_read != (off_t) spte->read_bytes)
            {
              frame_free (kpage);
              return false;
            }
        }
      /* Zero out remaining bytes */
      memset (kpage + spte->read_bytes, 0, spte->zero_bytes);
    }
  else
    {
      /* Zero fill (PAGE_STACK or BSS) - file is NULL */
      memset (kpage, 0, PGSIZE);
    }
  
  /* Install page into page table */
  if (t->pagedir == NULL)
    {
      frame_free (kpage);
      return false;
    }
  
  if (!pagedir_set_page (t->pagedir, spte->vaddr, kpage, spte->writable))
    {
      /* pagedir_set_page failed - likely due to page table allocation failure */
      frame_free (kpage);
      return false;
    }
  
  spte->is_loaded = true;
  
  return true;
}

/* Remove SPT entry */
void
spt_remove_entry (struct hash *spt, struct spt_entry *spte)
{
  hash_delete (spt, &spte->elem);
  free (spte);
}

/* Check if stack access is valid */
bool
is_valid_stack_access (void *fault_addr, void *esp)
{
  /* Must be user virtual address */
  if (!is_user_vaddr (fault_addr))
    return false;
  
  /* Stack bottom limit: PHYS_BASE - 8MB */
  void *stack_bottom = (uint8_t *) PHYS_BASE - (1 << 23);
  if (fault_addr < stack_bottom)
    return false;
  
  /* If ESP is not valid, check if fault address is in stack region */
  if (esp == NULL || !is_user_vaddr (esp))
    {
      /* ESP not yet set or invalid - allow if in stack region */
      void *stack_top = (uint8_t *) PHYS_BASE;
      return (fault_addr >= stack_bottom && fault_addr < stack_top);
    }
  
  /* Allow access within 32 bytes below ESP (PUSHA instruction) */
  if (fault_addr >= (uint8_t *)esp - 32)
    return true;
  
  return false;
}

/* Grow stack by allocating new page */
bool
grow_stack (void *fault_page)
{
  struct thread *t = thread_current ();
  
  /* Check if stack page already exists in SPT */
  struct spt_entry *spte = spt_lookup (&t->spt, fault_page);
  if (spte != NULL)
    {
      /* Stack page already exists - just load it */
      if (!spte->is_loaded)
        {
          if (!spt_load_page (spte))
            return false;
        }
      return true;
    }
  
  /* Create SPT entry for new stack page */
  spte = spt_create_entry (&t->spt, fault_page, PAGE_STACK,
                            true, NULL, 0, 0, PGSIZE);
  if (spte == NULL)
    return false;
  
  /* Load page immediately */
  if (!spt_load_page (spte))
    {
      spt_remove_entry (&t->spt, spte);
      return false;
    }
  
  return true;
}

