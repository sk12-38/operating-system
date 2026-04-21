#include "userprog/syscall.h"
#include <stdio.h>
#include <syscall-nr.h>
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "threads/vaddr.h"      /* is_user_vaddr(), PHYS_BASE */
#include "userprog/pagedir.h"   /* pagedir_get_page() */
#include "userprog/process.h"   /* process_execute, process_wait */
#include "filesys/filesys.h"    /* filesys_open, filesys_create, filesys_remove */
#include "filesys/file.h"       /* file_read, file_write, file_length, file_tell, file_seek, file_close */
#include "filesys/directory.h"  /* NAME_MAX */
#include "devices/input.h"      /* input_getc() */
#include "devices/shutdown.h"   /* shutdown_power_off() */
#include "threads/synch.h"      /* lock_init, lock_acquire, lock_release */
#include "threads/malloc.h"     /* malloc, free */
#include "vm/page.h"
#include "vm/frame.h"

/* ===== User memory pre-validation helpers (syscall.c local) ===== */

#include <string.h>
#include <stdint.h>

#define SYSCALL_BAD_EXIT (-1)

/* 파일시스템 동기화 락 */
struct lock filesys_lock;

/* Memory-mapped file structure */
struct mmap_file
  {
    int mapid;              /* Mapping ID */
    struct file *file;      /* File pointer */
    void *start_addr;       /* Start address */
    size_t page_count;      /* Number of pages */
    struct list_elem elem;  /* List element */
  };

/* Forward declarations */
void sys_exit (int status);
void init_fd_table (struct thread *t);
int fibonacci_impl (int n);
int max_of_four_int_impl (int a, int b, int c, int d);

/* 잘못된 사용자 포인터 발견 시 프로세스 종료. */
static void
__attribute__((noreturn)) die_bad_userptr (void) {
  sys_exit(-1);
  __builtin_unreachable();
}

/* [uaddr, uaddr+size) 범위를 페이지 경계 단위로 훑으며
   - 유저 영역인지 (is_user_vaddr)
   - 실제 매핑되어 있는지 (pagedir_get_page)
   를 모두 확인. 하나라도 실패면 프로세스 종료. */
static void
validate_user_range (const void *uaddr, size_t size) {
  if (uaddr == NULL) die_bad_userptr();
  
  /* 오버플로 체크 */
  if ((uintptr_t)uaddr + size < (uintptr_t)uaddr) die_bad_userptr();
  
  const uint8_t *u = (const uint8_t *)uaddr;
  const uint8_t *end = u + size;

  if (!is_user_vaddr(u) || (size > 0 && !is_user_vaddr(end - 1)))
    die_bad_userptr();

  struct thread *t = thread_current();
  uint32_t *pd = t->pagedir;
  while (u < end) {
    void *page = pg_round_down (u);
    struct spt_entry *spte = spt_lookup (&t->spt, page);
    
    if (spte != NULL) {
      /* Page exists in SPT: ensure it's loaded */
      if (!spte->is_loaded) {
        if (!spt_load_page (spte)) {
          die_bad_userptr();
        }
      }
    } else {
      /* Page not in SPT: check if it's loaded in page table */
      if (pagedir_get_page(pd, u) == NULL) {
        die_bad_userptr();
      }
    }
    
    uintptr_t next_pg = ((uintptr_t)u & ~PGMASK) + PGSIZE;
    u = (const uint8_t *)(next_pg < (uintptr_t)end ? next_pg : (uintptr_t)end);
  }
}

/* 단일 포인터(4바이트 읽기 용) 빠른 체크 */
static inline void
validate_user_ptr (const void *uaddr) {
  validate_user_range(uaddr, sizeof(uint32_t));
}

/* user -> kernel 안전 복사 (사전 전체 범위 검증 후 memcpy) */
static void
copy_from_user (void *dst_k, const void *src_u, size_t n) {
  if (n == 0) return;
  validate_user_range(src_u, n);
  memcpy(dst_k, src_u, n);
}

/* kernel -> user 안전 복사 (사전 전체 범위 검증 후 memcpy) */
static void
copy_to_user (void *dst_u, const void *src_k, size_t n) {
  if (n == 0) return;
  validate_user_range(dst_u, n);
  
  /* VM: Check if writable by checking SPT */
  struct thread *t = thread_current ();
  const uint8_t *u = (const uint8_t *)dst_u;
  const uint8_t *end = u + n;
  
  while (u < end) {
    void *page = pg_round_down (u);
    struct spt_entry *spte = spt_lookup (&t->spt, page);
    
    /* If page exists in SPT, check if writable */
    if (spte != NULL && !spte->writable)
      die_bad_userptr();
    
    uintptr_t next_pg = ((uintptr_t)u & ~PGMASK) + PGSIZE;
    u = (const uint8_t *)(next_pg < (uintptr_t)end ? next_pg : (uintptr_t)end);
  }
  
  memcpy(dst_u, src_k, n);
}

/* NUL-terminated 문자열을 cap 바이트 한도 내에서 커널 버퍼로 복사.
   cap 내에 NUL이 없으면 종료. 반환값은 복사한 총 바이트 수(널 포함). */
static size_t
copy_in_string (char *dst_k, const char *src_u, size_t cap) {
  size_t i = 0;
  while (i < cap) {
    validate_user_range(src_u + i, 1);
    char c = *(const volatile char *)(src_u + i);
    dst_k[i++] = c;
    if (c == '\0') return i;
  }
  die_bad_userptr();
}

/* 사용자 스택에서 32비트 정수 하나 읽기 */
static int32_t
fetch_u32 (const void *uaddr) {
  validate_user_ptr(uaddr);
  return *(const int32_t *)uaddr;
}

/* 프로세스별 FD 테이블 초기화 */
void
init_fd_table (struct thread *t) {
  for (int i = 0; i < FD_TABLE_MAX; i++)
    t->fd_table[i] = NULL;
  t->next_fd = 2;  /* 0: stdin, 1: stdout */
  t->exec_file = NULL;
  t->exit_status = 0;
}

/* 파일 디스크립터 할당 */
static int
allocate_fd (struct thread *t, struct file *file) {
  for (int i = t->next_fd; i < FD_TABLE_MAX; i++) {
    if (t->fd_table[i] == NULL) {
      t->fd_table[i] = file;
      t->next_fd = i + 1;
      return i;
    }
  }
  return -1;
}

/* 파일 디스크립터 해제 */
static void
deallocate_fd (struct thread *t, int fd) {
  if (fd >= 2 && fd < FD_TABLE_MAX) {
    if (t->fd_table[fd] != NULL) {
      file_close (t->fd_table[fd]);
      t->fd_table[fd] = NULL;
    }
  }
}

/* 파일 디스크립터로 파일 구조체 가져오기 */
static struct file *
get_file (struct thread *t, int fd) {
  if (fd < 0 || fd >= FD_TABLE_MAX)
    return NULL;
  return t->fd_table[fd];
}

/* 프로세스 종료 및 리소스 정리 */
void
sys_exit (int status) {
  struct thread *t = thread_current ();
  
  /* exit_status 설정 */
  t->exit_status = status;
  
  /* 부모에게 전달할 exit_status 설정 */
  if (t->child_status != NULL) {
    t->child_status->exit_status = status;
    t->child_status->exited = true;
  }
  
  /* thread_exit()이 process_exit()을 호출하여 나머지 정리 수행 */
  thread_exit ();
}

static void syscall_handler (struct intr_frame *);

void
syscall_init (void) 
{
  lock_init (&filesys_lock);
  intr_register_int (0x30, 3, INTR_ON, syscall_handler, "syscall");
}

static void
syscall_handler (struct intr_frame *f) 
{
  struct thread *t = thread_current ();
  
  /* 시스템콜 번호는 유저 스택 f->esp의 최상단에 놓임 */
  const void *usp = f->esp;
  validate_user_ptr(usp);
  int sysno = *(const int *)usp;
  
  /* 시스템콜별 포인터 인자들은 반드시 사전 검증 */
  switch (sysno) {

    case SYS_HALT: { /* void halt(void) */
      shutdown_power_off ();
      break;
    }

    case SYS_EXIT: { /* void exit(int status) */
      int status = fetch_u32((const uint8_t*)usp + 4);
      sys_exit (status);
      break;
    }

    case SYS_EXEC: { /* tid_t exec(const char *cmd_line) */
      const char *u_str = (const char *) fetch_u32((const uint8_t*)usp + 4);
      char kcmd[256];
      copy_in_string(kcmd, u_str, sizeof kcmd);

      tid_t child_tid = process_execute (kcmd);
      f->eax = (tid_t) child_tid;
      break;
    }

    case SYS_WAIT: { /* int wait(pid_t pid) */
      tid_t pid = fetch_u32((const uint8_t*)usp + 4);
      
      int exit_status = process_wait (pid);
      f->eax = exit_status;
      break;
    }

    case SYS_CREATE: { /* bool create(const char *file, unsigned initial_size) */
      const char *u_file = (const char *) fetch_u32((const uint8_t*)usp + 4);
      unsigned initial_size = (unsigned) fetch_u32((const uint8_t*)usp + 8);
      char kfile[512];  /* 버퍼 크기를 512로 증가 */
      copy_in_string(kfile, u_file, sizeof kfile);

      /* 파일명 길이 검사 (Base File System 제약사항: 최대 14자) */
      if (strlen(kfile) > NAME_MAX) {
        f->eax = false;
        break;
      }

      lock_acquire (&filesys_lock);
      f->eax = filesys_create (kfile, initial_size);
      lock_release (&filesys_lock);
      break;
    }

    case SYS_REMOVE: { /* bool remove(const char *file) */
      const char *u_file = (const char *) fetch_u32((const uint8_t*)usp + 4);
      char kfile[256];
      copy_in_string(kfile, u_file, sizeof kfile);

      /* 파일명 길이 검사 (Base File System 제약사항: 최대 14자) */
      if (strlen(kfile) > NAME_MAX) {
        f->eax = false;
        break;
      }

      lock_acquire (&filesys_lock);
      f->eax = filesys_remove (kfile);
      lock_release (&filesys_lock);
      break;
    }

    case SYS_OPEN: { /* int open(const char *file) */
      const char *u_file = (const char *) fetch_u32((const uint8_t*)usp + 4);
      char kfile[256];
      copy_in_string(kfile, u_file, sizeof kfile);

      if (t->name != NULL && t->name[0] == 'c' && t->name[5] == '-')
        {
        }

      /* 파일명 길이 검사 (Base File System 제약사항: 최대 14자) */
      if (strlen(kfile) > NAME_MAX) {
        if (t->name != NULL && t->name[0] == 'c' && t->name[5] == '-')
          {
          }
        f->eax = -1;
        break;
      }

      lock_acquire (&filesys_lock);
      struct file *file = filesys_open (kfile);
      lock_release (&filesys_lock);
      
      if (file == NULL) {
        if (t->name != NULL && t->name[0] == 'c' && t->name[5] == '-')
          {
          }
        f->eax = -1;
      } else {
        int fd = allocate_fd (t, file);
        if (fd == -1) {
          if (t->name != NULL && t->name[0] == 'c' && t->name[5] == '-')
            {
            }
          file_close (file);
          f->eax = -1;
        } else {
          if (t->name != NULL && t->name[0] == 'c' && t->name[5] == '-')
            {
            }
          f->eax = fd;
        }
      }
      break;
    }

    case SYS_FILESIZE: { /* int filesize(int fd) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      
      if (fd < 2) {
        f->eax = -1;
      } else {
        struct file *file = get_file (t, fd);
        if (file == NULL) {
          f->eax = -1;
        } else {
          f->eax = file_length (file);
        }
      }
      break;
    }

    case SYS_READ: { /* int read(int fd, void *buffer, unsigned size) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      void *ubuf = (void *) fetch_u32((const uint8_t*)usp + 8);
      unsigned size = (unsigned) fetch_u32((const uint8_t*)usp + 12);

      /* size=0이면 즉시 0 반환 */
      if (size == 0) {
        f->eax = 0;
        break;
      }

      validate_user_range(ubuf, size);

      if (fd == 0) { /* stdin */
        char *kbuf = malloc (size);
        if (kbuf == NULL) {
          f->eax = -1;
        } else {
          for (unsigned i = 0; i < size; i++) {
            kbuf[i] = input_getc ();
          }
          copy_to_user (ubuf, kbuf, size);
          free (kbuf);
          f->eax = size;
        }
      } else if (fd == 1) { /* stdout */
        f->eax = -1; /* stdout에서 읽기 불가 */
      } else {
        struct file *file = get_file (t, fd);
        if (file == NULL) {
          f->eax = -1;
        } else {
          char *kbuf = malloc (size);
          if (kbuf == NULL) {
            f->eax = -1;
          } else {
            lock_acquire (&filesys_lock);
            off_t bytes_read = file_read (file, kbuf, size);
            lock_release (&filesys_lock);
            copy_to_user (ubuf, kbuf, bytes_read);
            free (kbuf);
            f->eax = bytes_read;
          }
        }
      }
      break;
    }

    case SYS_WRITE: { /* int write(int fd, const void *buffer, unsigned size) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      const void *ubuf = (const void *) fetch_u32((const uint8_t*)usp + 8);
      unsigned size = (unsigned) fetch_u32((const uint8_t*)usp + 12);

      /* size=0이면 즉시 0 반환 */
      if (size == 0) {
        f->eax = 0;
        break;
      }

      validate_user_range(ubuf, size);

      if (fd == 1) { /* stdout */
        char *kbuf = malloc (size);
        if (kbuf == NULL) {
          f->eax = -1;
        } else {
          copy_from_user (kbuf, ubuf, size);
          putbuf (kbuf, size);
          free (kbuf);
          f->eax = size;
        }
      } else if (fd == 0) { /* stdin */
        f->eax = -1; /* stdin에 쓰기 불가 */
      } else {
        struct file *file = get_file (t, fd);
        if (file == NULL) {
          f->eax = -1;
        } else {
          char *kbuf = malloc (size);
          if (kbuf == NULL) {
            f->eax = -1;
          } else {
            copy_from_user (kbuf, ubuf, size);
            lock_acquire (&filesys_lock);
            off_t bytes_written = file_write (file, kbuf, size);
            lock_release (&filesys_lock);
            free (kbuf);
            f->eax = bytes_written;
          }
        }
      }
      break;
    }

    case SYS_SEEK: { /* void seek(int fd, unsigned position) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      unsigned position = (unsigned) fetch_u32((const uint8_t*)usp + 8);
      
      if (fd >= 2) {
        struct file *file = get_file (t, fd);
        if (file != NULL) {
          lock_acquire (&filesys_lock);
          file_seek (file, position);
          lock_release (&filesys_lock);
        }
      }
      break;
    }

    case SYS_TELL: { /* unsigned tell(int fd) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      
      if (fd < 2) {
        f->eax = (uint32_t)-1;
      } else {
        struct file *file = get_file (t, fd);
        if (file == NULL) {
          f->eax = (uint32_t)-1;
        } else {
          f->eax = file_tell (file);
        }
      }
      break;
    }

    case SYS_CLOSE: { /* void close(int fd) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      if (fd >= 2) {
        deallocate_fd (t, fd);
      }
      break;
    }

    case SYS_FIBONACCI: { /* int fibonacci(int n) */
      int n = fetch_u32((const uint8_t*)usp + 4);
      f->eax = fibonacci_impl (n);
      break;
    }

    case SYS_MAX_OF_FOUR_INT: { /* int max_of_four_int(int a, int b, int c, int d) */
      int a = fetch_u32((const uint8_t*)usp + 4);
      int b = fetch_u32((const uint8_t*)usp + 8);
      int c = fetch_u32((const uint8_t*)usp + 12);
      int d = fetch_u32((const uint8_t*)usp + 16);
      f->eax = max_of_four_int_impl (a, b, c, d);
      break;
    }

    case SYS_MMAP: { /* int mmap(int fd, void *addr) */
      int fd = fetch_u32((const uint8_t*)usp + 4);
      void *addr = (void *) fetch_u32((const uint8_t*)usp + 8);
      f->eax = sys_mmap (fd, addr);
      break;
    }

    case SYS_MUNMAP: { /* void munmap(int mapping) */
      int mapid = fetch_u32((const uint8_t*)usp + 4);
      sys_munmap (mapid);
      break;
    }

    default:
      /* 미구현/알 수 없는 시스템콜 → 종료 */
      printf ("Unknown system call %d\n", sysno);
      sys_exit (-1);
  }
}

/* ===== Memory Mapped Files ===== */

/* Find mmap_file by mapid */
static struct mmap_file *
find_mmap (struct thread *t, int mapid)
{
  struct list_elem *e;
  
  for (e = list_begin (&t->mmap_list); e != list_end (&t->mmap_list);
       e = list_next (e))
    {
      struct mmap_file *mf = list_entry (e, struct mmap_file, elem);
      if (mf->mapid == mapid)
        return mf;
    }
  return NULL;
}

/* Memory map a file */
int
sys_mmap (int fd, void *addr)
{
  struct thread *t = thread_current ();
  
  /* Check for invalid parameters */
  if (addr == NULL || pg_ofs (addr) != 0 || fd <= 1)
    return -1;
  
  if (!is_user_vaddr (addr))
    return -1;
  
  /* Get file from fd */
  struct file *f = get_file (t, fd);
  if (f == NULL)
    return -1;
  
  /* Get file size */
  lock_acquire (&filesys_lock);
  size_t file_size = file_length (f);
  lock_release (&filesys_lock);
  
  if (file_size == 0)
    return -1;
  
  /* Reopen file for independent file descriptor */
  lock_acquire (&filesys_lock);
  struct file *reopened = file_reopen (f);
  lock_release (&filesys_lock);
  
  if (reopened == NULL)
    return -1;
  
  /* Calculate number of pages needed */
  size_t page_count = (file_size + PGSIZE - 1) / PGSIZE;
  
  /* Check if any page is already mapped */
  for (size_t i = 0; i < page_count; i++)
    {
      void *upage = (uint8_t *) addr + i * PGSIZE;
      
      if (spt_lookup (&t->spt, upage) != NULL)
        {
          /* Already mapped - fail */
          lock_acquire (&filesys_lock);
          file_close (reopened);
          lock_release (&filesys_lock);
          return -1;
        }
    }
  
  /* Create SPT entries for all pages */
  for (size_t i = 0; i < page_count; i++)
    {
      void *upage = (uint8_t *) addr + i * PGSIZE;
      
      size_t read_bytes = (i == page_count - 1 && file_size % PGSIZE != 0) 
                          ? file_size % PGSIZE : PGSIZE;
      size_t zero_bytes = PGSIZE - read_bytes;
      
      struct spt_entry *spte = spt_create_entry (&t->spt, upage, PAGE_MMAP,
                                                  true, reopened, i * PGSIZE,
                                                  read_bytes, zero_bytes);
      if (spte == NULL)
        {
          /* Failed - rollback */
          for (size_t j = 0; j < i; j++)
            {
              void *rollback_page = (uint8_t *) addr + j * PGSIZE;
              struct spt_entry *rollback_spte = spt_lookup (&t->spt, rollback_page);
              if (rollback_spte != NULL)
                spt_remove_entry (&t->spt, rollback_spte);
            }
          lock_acquire (&filesys_lock);
          file_close (reopened);
          lock_release (&filesys_lock);
          return -1;
        }
    }
  
  /* Create mmap_file structure */
  struct mmap_file *mf = malloc (sizeof (struct mmap_file));
  if (mf == NULL)
    {
      /* Failed - rollback */
      for (size_t i = 0; i < page_count; i++)
        {
          void *upage = (uint8_t *) addr + i * PGSIZE;
          struct spt_entry *spte = spt_lookup (&t->spt, upage);
          if (spte != NULL)
            spt_remove_entry (&t->spt, spte);
        }
      lock_acquire (&filesys_lock);
      file_close (reopened);
      lock_release (&filesys_lock);
      return -1;
    }
  
  mf->mapid = t->next_mapid++;
  mf->file = reopened;
  mf->start_addr = addr;
  mf->page_count = page_count;
  list_push_back (&t->mmap_list, &mf->elem);
  
  return mf->mapid;
}

/* Unmap a memory-mapped file */
void
sys_munmap (int mapid)
{
  struct thread *t = thread_current ();
  struct mmap_file *mf = find_mmap (t, mapid);
  
  if (mf == NULL)
    return;
  
  /* Process all pages */
  for (size_t i = 0; i < mf->page_count; i++)
    {
      void *upage = (uint8_t *) mf->start_addr + i * PGSIZE;
      struct spt_entry *spte = spt_lookup (&t->spt, upage);
      
      if (spte == NULL)
        continue;
      
      /* If page is loaded, write back if dirty and free frame */
      if (spte->is_loaded)
        {
          void *kpage = pagedir_get_page (t->pagedir, upage);
          
          if (kpage != NULL)
            {
              if (pagedir_is_dirty (t->pagedir, upage))
                {
                  lock_acquire (&filesys_lock);
                  file_write_at (mf->file, kpage, spte->read_bytes, spte->file_offset);
                  lock_release (&filesys_lock);
                }
              
              /* Mark as not loaded first to prevent eviction */
              spte->is_loaded = false;
              
              /* Clear page table entry and free frame */
              pagedir_clear_page (t->pagedir, upage);
              frame_free (kpage);
            }
          else
            {
              spte->is_loaded = false;
            }
        }
      else
        {
          spte->is_loaded = false;
        }
      
      /* Remove SPT entry from hash table */
      hash_delete (&t->spt, &spte->elem);
      
      /* Free SPT entry (don't call spt_destroy_func since we already handled cleanup) */
      free (spte);
    }
  
  /* Close file and free mmap_file structure */
  lock_acquire (&filesys_lock);
  file_close (mf->file);
  lock_release (&filesys_lock);
  
  list_remove (&mf->elem);
  free (mf);
}

/* ===== Project 1 Additional System Call Implementations ===== */

/* Fibonacci number calculation.
   Returns the nth Fibonacci number.
   fibonacci(0) = 0, fibonacci(1) = 1,
   fibonacci(n) = fibonacci(n-1) + fibonacci(n-2) for n >= 2 */
int
fibonacci_impl (int n)
{
  /* Base cases */
  if (n <= 0)
    return 0;
  if (n == 1)
    return 1;
  
  /* Iterative approach for efficiency (avoid stack overflow) */
  int prev = 0;
  int curr = 1;
  int next;
  
  for (int i = 2; i <= n; i++)
    {
      next = prev + curr;
      prev = curr;
      curr = next;
    }
  
  return curr;
}

/* Returns the maximum of four integers. */
int
max_of_four_int_impl (int a, int b, int c, int d)
{
  int max = a;
  
  if (b > max)
    max = b;
  if (c > max)
    max = c;
  if (d > max)
    max = d;
  
  return max;
}