#include "vm/swap.h"
#include <bitmap.h>
#include <debug.h>
#include "threads/synch.h"
#include "threads/vaddr.h"
#include "devices/block.h"

/* Sectors per page (4096 bytes / 512 bytes = 8 sectors) */
#define SECTORS_PER_PAGE (PGSIZE / BLOCK_SECTOR_SIZE)

/* Swap table */
static struct block *swap_block;
static struct bitmap *swap_bitmap;
static struct lock swap_lock;

/* Initialize swap disk */
void
swap_init (void)
{
  /* Get swap block device */
  swap_block = block_get_role (BLOCK_SWAP);
  if (swap_block == NULL)
    {
      /* No swap device available - system can still run without swap */
      swap_bitmap = NULL;
      return;
    }
  
  /* Calculate number of swap slots (pages) */
  block_sector_t swap_size = block_size (swap_block);
  size_t swap_slots = swap_size / SECTORS_PER_PAGE;
  
  /* Create bitmap to track free swap slots */
  swap_bitmap = bitmap_create (swap_slots);
  if (swap_bitmap == NULL)
    PANIC ("Failed to create swap bitmap");
  
  /* All slots initially free */
  bitmap_set_all (swap_bitmap, false);
  
  lock_init (&swap_lock);
}

/* Swap out a page to disk */
size_t
swap_out (void *kpage)
{
  if (swap_block == NULL || swap_bitmap == NULL)
    return SIZE_MAX;  /* No swap device available */
  
  lock_acquire (&swap_lock);
  
  /* Find free swap slot */
  size_t slot = bitmap_scan_and_flip (swap_bitmap, 0, 1, false);
  if (slot == BITMAP_ERROR)
    {
      lock_release (&swap_lock);
      return SIZE_MAX;  /* Swap disk is full */
    }
  
  /* Write page to swap disk (8 sectors) */
  for (size_t i = 0; i < SECTORS_PER_PAGE; i++)
    {
      block_sector_t sector = slot * SECTORS_PER_PAGE + i;
      block_write (swap_block, sector, (uint8_t *) kpage + i * BLOCK_SECTOR_SIZE);
    }
  
  lock_release (&swap_lock);
  
  return slot;
}

/* Swap in a page from disk */
void
swap_in (size_t slot, void *kpage)
{
  ASSERT (swap_block != NULL);
  ASSERT (swap_bitmap != NULL);
  
  lock_acquire (&swap_lock);
  
  /* Check if slot is actually in use */
  if (!bitmap_test (swap_bitmap, slot))
    PANIC ("Swapping in free slot");
  
  /* Read page from swap disk (8 sectors) */
  for (size_t i = 0; i < SECTORS_PER_PAGE; i++)
    {
      block_sector_t sector = slot * SECTORS_PER_PAGE + i;
      block_read (swap_block, sector, (uint8_t *) kpage + i * BLOCK_SECTOR_SIZE);
    }
  
  /* Free the swap slot */
  bitmap_set (swap_bitmap, slot, false);
  
  lock_release (&swap_lock);
}

/* Free a swap slot without reading */
void
swap_free (size_t slot)
{
  ASSERT (swap_block != NULL);
  ASSERT (swap_bitmap != NULL);
  
  lock_acquire (&swap_lock);
  
  /* Check if slot is actually in use */
  if (!bitmap_test (swap_bitmap, slot))
    PANIC ("Freeing free swap slot");
  
  /* Mark slot as free */
  bitmap_set (swap_bitmap, slot, false);
  
  lock_release (&swap_lock);
}

