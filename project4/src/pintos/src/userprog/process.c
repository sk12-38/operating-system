#include "userprog/process.h"
#include "userprog/syscall.h"
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/palloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "threads/synch.h"
#include "threads/malloc.h"
#include "vm/page.h"
#include "vm/frame.h"

/* Filesystem lock (declared in syscall.c) */
extern struct lock filesys_lock;

static thread_func start_process NO_RETURN;
static bool load (const char *cmdline, void (**eip) (void), void **esp);
static bool build_user_stack (void **esp, char *argv[], int argc);

/* start_process에 전달할 정보 구조체 */
struct process_info
  {
    char *cmdline;                  /* 명령행 문자열 */
    struct child_status *status;    /* 자식 상태 노드 */
    struct thread *parent;          /* 부모 스레드 포인터 */
  };

/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   thread id, or TID_ERROR if the thread cannot be created. */
tid_t
process_execute (const char *file_name) 
{
  char *fn_copy;
  tid_t tid;
  struct thread *cur = thread_current ();

  /* Make a copy of FILE_NAME.
     Otherwise there's a race between the caller and load(). */
  fn_copy = palloc_get_page (0);
  if (fn_copy == NULL)
    return TID_ERROR;
  strlcpy (fn_copy, file_name, PGSIZE);

  /* 프로그램 이름 추출 (첫 번째 토큰) */
  char prog_name[16];
  char *save_ptr;
  char *token = strtok_r (fn_copy, " ", &save_ptr);
  if (token != NULL)
    strlcpy (prog_name, token, sizeof prog_name);
  else
    strlcpy (prog_name, file_name, sizeof prog_name);
  
  /* fn_copy 복원 (strtok_r이 수정했으므로) */
  strlcpy (fn_copy, file_name, PGSIZE);

  /* 자식 상태 노드 생성 */
  struct child_status *child = malloc (sizeof (struct child_status));
  if (child == NULL)
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  
  child->load_done = false;
  child->load_success = false;
  child->exit_status = -1;
  child->exited = false;
  child->waited = false;
  sema_init (&child->load_sema, 0);
  sema_init (&child->wait_sema, 0);

  /* process_info 구조체 생성 */
  struct process_info *pinfo = malloc (sizeof (struct process_info));
  if (pinfo == NULL)
    {
      palloc_free_page (fn_copy);
      free (child);
      return TID_ERROR;
    }
  pinfo->cmdline = fn_copy;
  pinfo->status = child;
  pinfo->parent = cur;

  /* Create a new thread to execute FILE_NAME. */
  tid = thread_create (prog_name, PRI_DEFAULT, start_process, pinfo);
  if (tid == TID_ERROR)
    {
      palloc_free_page (fn_copy);
      free (child);
      free (pinfo);
      return TID_ERROR;
    }
  
  /* 자식 상태 노드 설정 */
  child->tid = tid;
  list_push_back (&cur->children, &child->elem);

  /* 자식의 로드 완료 대기 */
  sema_down (&child->load_sema);

  /* 로드 실패 시 TID_ERROR 반환 */
  if (!child->load_success)
    return TID_ERROR;
  
  return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void
start_process (void *pinfo_)
{
  struct process_info *pinfo = pinfo_;
  char *cmdline = pinfo->cmdline;
  struct child_status *status = pinfo->status;
 
  struct intr_frame if_;
  bool success;

  /* Initialize FD table for this thread */
  struct thread *t = thread_current ();
  init_fd_table (t);
  
  /* 부모 관계 설정 */
  t->parent = pinfo->parent;
  t->child_status = status;

  /* 1. Initialize interrupt frame and load executable. */
  memset (&if_, 0, sizeof if_);
  if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
  if_.cs = SEL_UCSEG;
  if_.eflags = FLAG_IF | FLAG_MBS;
  
  /* 2. load ELF and build user stack */
  success = load (cmdline, &if_.eip, &if_.esp);
  
  /* 부모에게 로드 결과 알림 */
  status->load_done = true;
  status->load_success = success;
  sema_up (&status->load_sema);
  
  /* If load failed, quit. */
  if (!success) 
    {
      /* 로드 실패 시 자원 정리 (exit 메시지 출력 방지) */
      if (t->pagedir != NULL)
        {
          spt_destroy (&t->spt);
          pagedir_activate (NULL);
          pagedir_destroy (t->pagedir);
          t->pagedir = NULL;
        }
      palloc_free_page (cmdline);
      free (pinfo);
      thread_exit (); 
    }
  
  /* 3. free the raw file name page and process_info */
  palloc_free_page (cmdline);
  free (pinfo);

  /* 4. jump to the user process */
  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  asm volatile ("movl %0, %%esp; jmp intr_exit" : : "g" (&if_) : "memory");
  NOT_REACHED ();
}

/* Waits for thread TID to die and returns its exit status.  If
   it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If TID is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given TID, returns -1
   immediately, without waiting.

   This function will be implemented in problem 2-2.  For now, it
   does nothing. */
int
process_wait (tid_t child_tid) 
{
  struct thread *cur = thread_current ();
  struct child_status *child = NULL;
  
  /* 1. 부모의 children 리스트에서 child_tid 찾기 */
  struct list_elem *e;
  for (e = list_begin (&cur->children); e != list_end (&cur->children); e = list_next (e))
    {
      struct child_status *c = list_entry (e, struct child_status, elem);
      if (c->tid == child_tid)
        {
          child = c;
          break;
        }
    }
  
  /* 자식을 찾지 못했거나 유효하지 않은 pid */
  if (child == NULL)
    return -1;
  
  /* 이미 wait()이 호출된 경우 */
  if (child->waited)
    return -1;
  
  /* 자식이 아직 종료되지 않았으면 대기 */
  if (!child->exited)
    sema_down (&child->wait_sema);
  
  /* waited 플래그 설정 */
  child->waited = true;
  
  /* exit_status 읽기 */
  int exit_status = child->exit_status;
  
  /* children 리스트에서 제거 및 메모리 해제 */
  list_remove (&child->elem);
  free (child);
  
  return exit_status;
}

/* Free the current process's resources. */
void
process_exit (void)
{
  struct thread *cur = thread_current ();
  uint32_t *pd;
  
  /* 사용자 프로세스인 경우에만 종료 메시지 출력 (커널 스레드/halt 제외) */
  pd = cur->pagedir;
  if (pd != NULL)
    {
      printf ("%s: exit(%d)\n", cur->name, cur->exit_status);
    }
  
  /* 부모에게 종료 알림 */
  if (cur->child_status != NULL)
    {
      /* exited가 아직 설정되지 않았다면 (커널에 의한 강제 종료) */
      if (!cur->child_status->exited)
        {
          cur->child_status->exit_status = -1;
        }
      
      cur->child_status->exited = true;
      sema_up (&cur->child_status->wait_sema);
    }
  
  /* 모든 자식 프로세스의 child_status 정리 */
  /* 자식들이 이미 종료되었다면 메모리 해제, 아직 살아있다면 고아로 만듦 */
  while (!list_empty (&cur->children))
    {
      struct list_elem *e = list_front (&cur->children);
      struct child_status *child = list_entry (e, struct child_status, elem);
      list_remove (e);
      free (child);
    }
  
  /* 모든 열린 파일 디스크립터 정리 */
  for (int i = 0; i < FD_TABLE_MAX; i++)
    {
      if (cur->fd_table[i] != NULL)
        {
          file_close (cur->fd_table[i]);
          cur->fd_table[i] = NULL;
        }
    }
  
  /* Unmap all memory-mapped files */
  while (!list_empty (&cur->mmap_list))
    {
      struct list_elem *e = list_front (&cur->mmap_list);
      /* Extract mapid before munmap removes the element */
      struct mmap_file
        {
          int mapid;
          struct file *file;
          void *start_addr;
          size_t page_count;
          struct list_elem elem;
        };
      struct mmap_file *mf = list_entry (e, struct mmap_file, elem);
      int mapid = mf->mapid;
      sys_munmap (mapid);
    }
  
  /* 실행 파일에 대한 write 거부 해제 및 닫기 */
  if (cur->exec_file != NULL)
    {
      file_allow_write (cur->exec_file);
      file_close (cur->exec_file);
      cur->exec_file = NULL;
    }

  /* Destroy supplemental page table */
  if (pd != NULL)
    {
      spt_destroy (&cur->spt);
    }

  /* Destroy the current process's page directory and switch back
     to the kernel-only page directory. */
  if (pd != NULL) 
    {
      /* Correct ordering here is crucial.  We must set
         cur->pagedir to NULL before switching page directories,
         so that a timer interrupt can't switch back to the
         process page directory.  We must activate the base page
         directory before destroying the process's page
         directory, or our active page directory will be one
         that's been freed (and cleared). */
      cur->pagedir = NULL;
      pagedir_activate (NULL);
      pagedir_destroy (pd);
    }
}

/* Sets up the CPU for running user code in the current
   thread.
   This function is called on every context switch. */
void
process_activate (void)
{
  struct thread *t = thread_current ();

  /* Activate thread's page tables. */
  pagedir_activate (t->pagedir);

  /* Set thread's kernel stack for use in processing
     interrupts. */
  tss_update ();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32   /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32   /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32   /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16   /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr
  {
    unsigned char e_ident[16];
    Elf32_Half    e_type;
    Elf32_Half    e_machine;
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;
    Elf32_Off     e_phoff;
    Elf32_Off     e_shoff;
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;
    Elf32_Half    e_phnum;
    Elf32_Half    e_shentsize;
    Elf32_Half    e_shnum;
    Elf32_Half    e_shstrndx;
  };

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr
  {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
  };

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL    0            /* Ignore. */
#define PT_LOAD    1            /* Loadable segment. */
#define PT_DYNAMIC 2            /* Dynamic linking info. */
#define PT_INTERP  3            /* Name of dynamic loader. */
#define PT_NOTE    4            /* Auxiliary info. */
#define PT_SHLIB   5            /* Reserved. */
#define PT_PHDR    6            /* Program header table. */
#define PT_STACK   0x6474e551   /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1          /* Executable. */
#define PF_W 2          /* Writable. */
#define PF_R 4          /* Readable. */

static bool setup_stack (void **esp);
static bool validate_segment (const struct Elf32_Phdr *, struct file *);
static bool load_segment (struct file *file, off_t ofs, uint8_t *upage,
                          uint32_t read_bytes, uint32_t zero_bytes,
                          bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */
bool
load (const char *cmdline, void (**eip) (void), void **esp) 
{
  struct thread *t = thread_current ();
  struct Elf32_Ehdr ehdr;
  struct file *file = NULL;
  off_t file_ofs;
  bool success = false;
  int i;

  /* Parse command line */
  char *save_ptr = NULL;
  char *argv[64];
  int argc = 0;
  for (char *token = strtok_r((char *)cmdline, " ", &save_ptr);
       token != NULL && argc < 64;
       token = strtok_r(NULL, " ", &save_ptr)) {
    argv[argc++] = token;
  }
  /* no arguments */
  if (argc == 0) return false;
  char *file_name = argv[0];

  /* Allocate and activate page directory. */
  t->pagedir = pagedir_create ();
  if (t->pagedir == NULL) 
    goto done;
  pagedir_activate (t->pagedir);
  
  /* Initialize supplemental page table */
  if (!spt_init (&t->spt))
    goto done;

  /* Open executable file. */
  lock_acquire (&filesys_lock);
  file = filesys_open (file_name);
  lock_release (&filesys_lock);
  if (file == NULL) 
    {
      printf ("load: %s: open failed\n", file_name);
      goto done; 
    }

  /* Read and verify executable header. */
  if (file_read (file, &ehdr, sizeof ehdr) != sizeof ehdr
      || memcmp (ehdr.e_ident, "\177ELF\1\1\1", 7)
      || ehdr.e_type != 2
      || ehdr.e_machine != 3
      || ehdr.e_version != 1
      || ehdr.e_phentsize != sizeof (struct Elf32_Phdr)
      || ehdr.e_phnum > 1024) 
    {
      printf ("load: %s: error loading executable\n", file_name);
      goto done; 
    }

  /* Read program headers. */
  file_ofs = ehdr.e_phoff;
  for (i = 0; i < ehdr.e_phnum; i++) 
    {
      struct Elf32_Phdr phdr;

      if (file_ofs < 0 || file_ofs > file_length (file))
        goto done;
      file_seek (file, file_ofs);

      if (file_read (file, &phdr, sizeof phdr) != sizeof phdr)
        goto done;
      file_ofs += sizeof phdr;
      switch (phdr.p_type) 
        {
        case PT_NULL:
        case PT_NOTE:
        case PT_PHDR:
        case PT_STACK:
        default:
          /* Ignore this segment. */
          break;
        case PT_DYNAMIC:
        case PT_INTERP:
        case PT_SHLIB:
          goto done;
        case PT_LOAD:
          if (validate_segment (&phdr, file)) 
            {
              bool writable = (phdr.p_flags & PF_W) != 0;
              uint32_t file_page = phdr.p_offset & ~PGMASK;
              uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
              uint32_t page_offset = phdr.p_vaddr & PGMASK;
              uint32_t read_bytes, zero_bytes;
              struct file *segment_file = file;
              off_t segment_file_offset = file_page + page_offset;
              
              if (phdr.p_filesz > 0)
                {
                  /* Normal segment.
                     Read initial part from disk and zero the rest. */
                  read_bytes = page_offset + phdr.p_filesz;
                  zero_bytes = (ROUND_UP (page_offset + phdr.p_memsz, PGSIZE)
                                - read_bytes);
                  /* file_offset should account for page_offset in the first page */
                }
              else 
                {
                  /* Entirely zero (BSS segment).
                     Don't read anything from disk. */
                  read_bytes = 0;
                  zero_bytes = ROUND_UP (page_offset + phdr.p_memsz, PGSIZE);
                  segment_file = NULL;  /* No file for pure BSS */
                  segment_file_offset = 0;
                }
              
              if (!load_segment (segment_file, segment_file_offset, (void *) mem_page,
                                 read_bytes, zero_bytes, writable))
                goto done;
            }
          else
            goto done;
          break;
        }
    }

  /* Set up stack. */
  if (!setup_stack (esp))
    goto done;

  /* Build user stack with arguments. */
  if (!build_user_stack (esp, argv, argc))
    goto done;

  /* Start address. */
  *eip = (void (*) (void)) ehdr.e_entry;

  success = true;

 done:
  /* We arrive here whether the load is successful or not. */
  if (success)
    {
      /* 로드 성공 시: 실행 파일에 대한 write 거부 설정 */
      file_deny_write (file);
      t->exec_file = file;
    }
  else
    {
      /* 로드 실패 시: 파일 닫기 */
      file_close (file);
    }
  return success;
}

/* load() helpers. */

static bool install_page (void *upage, void *kpage, bool writable);

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool
validate_segment (const struct Elf32_Phdr *phdr, struct file *file) 
{
  /* p_offset and p_vaddr must have the same page offset. */
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK)) 
    return false; 

  /* p_offset must point within FILE. */
  if (phdr->p_offset > (Elf32_Off) file_length (file)) 
    return false;

  /* p_memsz must be at least as big as p_filesz. */
  if (phdr->p_memsz < phdr->p_filesz) 
    return false; 

  /* The segment must not be empty. */
  if (phdr->p_memsz == 0)
    return false;
  
  /* The virtual memory region must both start and end within the
     user address space range. */
  if (!is_user_vaddr ((void *) phdr->p_vaddr))
    return false;
  if (!is_user_vaddr ((void *) (phdr->p_vaddr + phdr->p_memsz)))
    return false;

  /* The region cannot "wrap around" across the kernel virtual
     address space. */
  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  /* Disallow mapping page 0.
     Not only is it a bad idea to map page 0, but if we allowed
     it then user code that passed a null pointer to system calls
     could quite likely panic the kernel by way of null pointer
     assertions in memcpy(), etc. */
  if (phdr->p_vaddr < PGSIZE)
    return false;

  /* It's okay. */
  return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool
load_segment (struct file *file, off_t ofs, uint8_t *upage,
              uint32_t read_bytes, uint32_t zero_bytes, bool writable) 
{
  ASSERT ((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT (pg_ofs (upage) == 0);
  ASSERT (ofs % PGSIZE == 0);

  struct thread *t = thread_current ();
  off_t file_offset = ofs;
  
  /* Create SPT entries for lazy loading */
  while (read_bytes > 0 || zero_bytes > 0) 
    {
      /* Calculate how to fill this page.
         We will read PAGE_READ_BYTES bytes from FILE
         and zero the final PAGE_ZERO_BYTES bytes. */
      size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
      size_t page_zero_bytes = PGSIZE - page_read_bytes;

      /* Check if page is already mapped */
      if (spt_lookup (&t->spt, upage) != NULL)
        {
          /* Page already exists - this should not happen for non-overlapping segments */
          return false;
        }

      /* For pages with read_bytes=0, file should be NULL (pure BSS) */
      struct file *page_file = (page_read_bytes > 0) ? file : NULL;
      off_t page_file_offset = (page_read_bytes > 0) ? file_offset : 0;

      /* Create SPT entry (lazy loading) */
      struct spt_entry *spte = spt_create_entry (&t->spt, upage,
                                                  PAGE_EXECUTABLE, writable,
                                                  page_file, page_file_offset,
                                                  page_read_bytes, page_zero_bytes);
      if (spte == NULL)
        return false;

      /* Advance. */
      read_bytes -= page_read_bytes;
      zero_bytes -= page_zero_bytes;
      upage += PGSIZE;
      file_offset += page_read_bytes;
    }
  return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. */
static bool
setup_stack (void **esp) 
{
  struct thread *t = thread_current ();
  void *upage = ((uint8_t *) PHYS_BASE) - PGSIZE;
  
  /* Create SPT entry for initial stack page */
  struct spt_entry *spte = spt_create_entry (&t->spt, upage, PAGE_STACK,
                                              true, NULL, 0, 0, 0);
  if (spte == NULL)
    return false;
  
  /* Load the initial stack page immediately */
  if (!spt_load_page (spte))
    {
      spt_remove_entry (&t->spt, spte);
      return false;
    }
  
  *esp = PHYS_BASE;
  return true;
}

/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool
install_page (void *upage, void *kpage, bool writable)
{
  struct thread *t = thread_current ();

  /* Verify that there's not already a page at that virtual
     address, then map our page there. */
  return (pagedir_get_page (t->pagedir, upage) == NULL
          && pagedir_set_page (t->pagedir, upage, kpage, writable));
}

/* My function to build the user stack */
/* 유저 스택에 argv/argc/fake return을 80x86 규약대로 배치한다.
   성공 시 *esp가 갱신되고 true, 실패 시 false. */
static bool
build_user_stack (void **esp, char *argv[], int argc)
{
  struct thread *t = thread_current ();
  
  /* 1) 인자 문자열들을 역순으로 복사하고, 각 시작주소를 기록 */
  void *arg_addrs[64];                 /* 필요 시 상한 늘리기 */
  for (int i = argc - 1; i >= 0; --i) {
    size_t len = strlen(argv[i]) + 1;  /* '\0' 포함 */
    *esp = (uint8_t *)(*esp) - len;
    /* VM: Stack growth will handle multi-page stacks */
    uintptr_t stack_limit = (uintptr_t) PHYS_BASE - (1 << 23);  // 8MB limit
    if ((uintptr_t)(*esp) < stack_limit) return false;
    
    /* Ensure page is loaded before writing */
    void *page = pg_round_down (*esp);
    struct spt_entry *spte = spt_lookup (&t->spt, page);
    if (spte == NULL) {
      /* Need to grow stack */
      if (!grow_stack (page))
        return false;
      spte = spt_lookup (&t->spt, page);
      if (spte == NULL)
        return false;
    }
    if (!spte->is_loaded) {
      if (!spt_load_page (spte))
        return false;
    }
    
    memcpy(*esp, argv[i], len);
    arg_addrs[i] = *esp;
  }

  /* 2) 4바이트 정렬 */
  uintptr_t misalign = (uintptr_t)(*esp) % 4;
  if (misalign) {
    *esp = (uint8_t *)(*esp) - misalign;
    /* Ensure page is loaded */
    void *page = pg_round_down (*esp);
    struct spt_entry *spte = spt_lookup (&t->spt, page);
    if (spte != NULL && !spte->is_loaded) {
      if (!spt_load_page (spte))
        return false;
    }
    memset(*esp, 0, misalign);         /* 패딩 채우기(선택, 디버깅 용이) */
  }

  /* Helper macro to ensure page is loaded before writing */
  #define ENSURE_PAGE_LOADED(addr) do { \
    void *page = pg_round_down (addr); \
    struct spt_entry *spte = spt_lookup (&t->spt, page); \
    if (spte == NULL) { \
      if (!grow_stack (page)) return false; \
      spte = spt_lookup (&t->spt, page); \
      if (spte == NULL) return false; \
    } \
    if (!spte->is_loaded) { \
      if (!spt_load_page (spte)) return false; \
    } \
  } while (0)

  /* 3) argv[argc] = NULL (센티넬) */
  *esp = (uint8_t *)(*esp) - sizeof(char *);
  ENSURE_PAGE_LOADED (*esp);
  *(char **)(*esp) = NULL;

  /* 4) 각 인자 포인터들을 역순으로 push */
  for (int i = argc - 1; i >= 0; --i) {
    *esp = (uint8_t *)(*esp) - sizeof(char *);
    ENSURE_PAGE_LOADED (*esp);
    *(char **)(*esp) = (char *)arg_addrs[i];
  }

  /* 5) argv(포인터 배열의 시작주소) */
  char **argv_on_stack = (char **)(*esp);
  *esp = (uint8_t *)(*esp) - sizeof(char **);
  ENSURE_PAGE_LOADED (*esp);
  *(char ***)(*esp) = argv_on_stack;

  /* 6) argc */
  *esp = (uint8_t *)(*esp) - sizeof(int);
  ENSURE_PAGE_LOADED (*esp);
  *(int *)(*esp) = argc;

  /* 7) fake return address */
  *esp = (uint8_t *)(*esp) - sizeof(void *);
  ENSURE_PAGE_LOADED (*esp);
  *(void **)(*esp) = 0;
  
  #undef ENSURE_PAGE_LOADED

  return true;
}
   