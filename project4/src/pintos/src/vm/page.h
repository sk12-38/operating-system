#ifndef VM_PAGE_H
#define VM_PAGE_H

#include <hash.h>
#include <stdbool.h>
#include <stdint.h>
#include "filesys/off_t.h"

/* Page types */
enum page_type
  {
    PAGE_EXECUTABLE,  /* Executable file page */
    PAGE_STACK,       /* Stack page */
    PAGE_MMAP,        /* Memory-mapped file page */
    PAGE_SWAP         /* Swapped page */
  };

/* Supplemental page table entry */
struct spt_entry
  {
    void *vaddr;              /* Virtual address (page-aligned) */
    enum page_type type;      /* Page type */
    bool is_loaded;           /* Is loaded in memory */
    bool writable;            /* Writable flag */
    
    /* File-backed page information */
    struct file *file;        /* File pointer */
    off_t file_offset;        /* Offset in file */
    uint32_t read_bytes;      /* Bytes to read from file */
    uint32_t zero_bytes;      /* Bytes to zero */
    
    /* Swap information */
    size_t swap_slot;         /* Swap slot index */
    
    struct hash_elem elem;    /* Hash table element */
  };

/* SPT management functions */
bool spt_init (struct hash *spt);
void spt_destroy (struct hash *spt);
struct spt_entry *spt_create_entry (struct hash *spt, void *vaddr,
                                     enum page_type type, bool writable,
                                     struct file *file, off_t file_offset,
                                     uint32_t read_bytes, uint32_t zero_bytes);
struct spt_entry *spt_lookup (struct hash *spt, void *vaddr);
bool spt_load_page (struct spt_entry *spte);
void spt_remove_entry (struct hash *spt, struct spt_entry *spte);

/* Stack growth functions */
bool is_valid_stack_access (void *fault_addr, void *esp);
bool grow_stack (void *fault_page);

#endif /* vm/page.h */

