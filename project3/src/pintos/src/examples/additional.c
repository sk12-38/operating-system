#include <stdio.h>
#include <syscall.h>
#include <stdlib.h>

int
main (int argc, char *argv[])
{
  if (argc != 5)
    {
      printf ("Usage: additional num1 num2 num3 num4\n");
      return EXIT_FAILURE;
    }

  int n1 = atoi (argv[1]);
  int n2 = atoi (argv[2]);
  int n3 = atoi (argv[3]);
  int n4 = atoi (argv[4]);

  /* Call fibonacci system call */
  int fib_result = fibonacci (n1);
  
  /* Call max_of_four_int system call */
  int max_result = max_of_four_int (n1, n2, n3, n4);

  /* Print results */
  printf ("%d %d\n", fib_result, max_result);
  
  return EXIT_SUCCESS;
}

