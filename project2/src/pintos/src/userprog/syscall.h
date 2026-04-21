#ifndef USERPROG_SYSCALL_H
#define USERPROG_SYSCALL_H

struct thread;

void syscall_init (void);
void sys_exit (int status);
void init_fd_table (struct thread *t);

#endif /* userprog/syscall.h */
