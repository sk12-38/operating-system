#ifndef THREADS_FIXED_POINT_H
#define THREADS_FIXED_POINT_H

/* Fixed-point arithmetic using 17.14 format.
   This means 17 bits for the integer part and 14 bits for the fractional part.
   The value is stored as an int, which is 32 bits on x86. */

#define FIXED_POINT_F 16384  /* 2^14 */

/* Convert integer N to fixed-point. */
#define FP_INT_TO_FP(N) ((N) * FIXED_POINT_F)

/* Convert fixed-point X to integer (rounding to nearest). */
#define FP_FP_TO_INT_ROUND(X) (((X) >= 0) ? \
                                (((X) + FIXED_POINT_F / 2) / FIXED_POINT_F) : \
                                (((X) - FIXED_POINT_F / 2) / FIXED_POINT_F))

/* Convert fixed-point X to integer (truncating). */
#define FP_FP_TO_INT(X) ((X) / FIXED_POINT_F)

/* Add two fixed-point numbers. */
#define FP_ADD(X, Y) ((X) + (Y))

/* Subtract fixed-point Y from fixed-point X. */
#define FP_SUB(X, Y) ((X) - (Y))

/* Add integer N to fixed-point X. */
#define FP_ADD_INT(X, N) ((X) + (N) * FIXED_POINT_F)

/* Subtract integer N from fixed-point X. */
#define FP_SUB_INT(X, N) ((X) - (N) * FIXED_POINT_F)

/* Multiply fixed-point X by fixed-point Y. */
#define FP_MUL(X, Y) (((int64_t) (X)) * (Y) / FIXED_POINT_F)

/* Multiply fixed-point X by integer N. */
#define FP_MUL_INT(X, N) ((X) * (N))

/* Divide fixed-point X by fixed-point Y. */
#define FP_DIV(X, Y) (((int64_t) (X)) * FIXED_POINT_F / (Y))

/* Divide fixed-point X by integer N. */
#define FP_DIV_INT(X, N) ((X) / (N))

#endif /* threads/fixed-point.h */

