/* C11/C17 atomics for x86-64 SysV. */
#ifndef __BCC_STDATOMIC_H
#define __BCC_STDATOMIC_H

#include <stdint.h>
#include <stddef.h>

#define ATOMIC_BOOL_LOCK_FREE 2
#define ATOMIC_CHAR_LOCK_FREE 2
#define ATOMIC_CHAR16_T_LOCK_FREE 2
#define ATOMIC_CHAR32_T_LOCK_FREE 2
#define ATOMIC_WCHAR_T_LOCK_FREE 2
#define ATOMIC_SHORT_LOCK_FREE 2
#define ATOMIC_INT_LOCK_FREE 2
#define ATOMIC_LONG_LOCK_FREE 2
#define ATOMIC_LLONG_LOCK_FREE 2
#define ATOMIC_POINTER_LOCK_FREE 2

typedef enum memory_order {
  memory_order_relaxed,
  memory_order_consume,
  memory_order_acquire,
  memory_order_release,
  memory_order_acq_rel,
  memory_order_seq_cst
} memory_order;

typedef _Atomic _Bool atomic_bool;
typedef _Atomic char atomic_char;
typedef _Atomic signed char atomic_schar;
typedef _Atomic unsigned char atomic_uchar;
typedef _Atomic short atomic_short;
typedef _Atomic unsigned short atomic_ushort;
typedef _Atomic int atomic_int;
typedef _Atomic unsigned int atomic_uint;
typedef _Atomic long atomic_long;
typedef _Atomic unsigned long atomic_ulong;
typedef _Atomic long long atomic_llong;
typedef _Atomic unsigned long long atomic_ullong;
typedef _Atomic unsigned short atomic_char16_t;
typedef _Atomic unsigned int atomic_char32_t;
typedef _Atomic wchar_t atomic_wchar_t;
typedef _Atomic int_least8_t atomic_int_least8_t;
typedef _Atomic uint_least8_t atomic_uint_least8_t;
typedef _Atomic int_least16_t atomic_int_least16_t;
typedef _Atomic uint_least16_t atomic_uint_least16_t;
typedef _Atomic int_least32_t atomic_int_least32_t;
typedef _Atomic uint_least32_t atomic_uint_least32_t;
typedef _Atomic int_least64_t atomic_int_least64_t;
typedef _Atomic uint_least64_t atomic_uint_least64_t;
typedef _Atomic int_fast8_t atomic_int_fast8_t;
typedef _Atomic uint_fast8_t atomic_uint_fast8_t;
typedef _Atomic int_fast16_t atomic_int_fast16_t;
typedef _Atomic uint_fast16_t atomic_uint_fast16_t;
typedef _Atomic int_fast32_t atomic_int_fast32_t;
typedef _Atomic uint_fast32_t atomic_uint_fast32_t;
typedef _Atomic int_fast64_t atomic_int_fast64_t;
typedef _Atomic uint_fast64_t atomic_uint_fast64_t;
typedef _Atomic intptr_t atomic_intptr_t;
typedef _Atomic uintptr_t atomic_uintptr_t;
typedef _Atomic size_t atomic_size_t;
typedef _Atomic ptrdiff_t atomic_ptrdiff_t;
typedef _Atomic intmax_t atomic_intmax_t;
typedef _Atomic uintmax_t atomic_uintmax_t;
typedef atomic_bool atomic_flag;

#define ATOMIC_VAR_INIT(value) (value)
#define ATOMIC_FLAG_INIT 0
#define kill_dependency(value) (value)
#define atomic_init __c11_atomic_init
#define atomic_is_lock_free __c11_atomic_is_lock_free
#define atomic_thread_fence __c11_atomic_thread_fence
#define atomic_signal_fence __c11_atomic_signal_fence

#define atomic_load_explicit __c11_atomic_load
#define atomic_store_explicit __c11_atomic_store
#define atomic_exchange_explicit __c11_atomic_exchange
#define atomic_compare_exchange_strong_explicit __c11_atomic_compare_exchange_strong
#define atomic_compare_exchange_weak_explicit __c11_atomic_compare_exchange_weak
#define atomic_fetch_add_explicit __c11_atomic_fetch_add
#define atomic_fetch_sub_explicit __c11_atomic_fetch_sub
#define atomic_fetch_and_explicit __c11_atomic_fetch_and
#define atomic_fetch_or_explicit __c11_atomic_fetch_or
#define atomic_fetch_xor_explicit __c11_atomic_fetch_xor

#define atomic_load(p) __c11_atomic_load((p), memory_order_seq_cst)
#define atomic_store(p, v) __c11_atomic_store((p), (v), memory_order_seq_cst)
#define atomic_exchange(p, v) __c11_atomic_exchange((p), (v), memory_order_seq_cst)
#define atomic_compare_exchange_strong(p, e, v) \
  __c11_atomic_compare_exchange_strong((p), (e), (v), memory_order_seq_cst, memory_order_seq_cst)
#define atomic_compare_exchange_weak(p, e, v) \
  __c11_atomic_compare_exchange_weak((p), (e), (v), memory_order_seq_cst, memory_order_seq_cst)
#define atomic_fetch_add(p, v) __c11_atomic_fetch_add((p), (v), memory_order_seq_cst)
#define atomic_fetch_sub(p, v) __c11_atomic_fetch_sub((p), (v), memory_order_seq_cst)
#define atomic_fetch_and(p, v) __c11_atomic_fetch_and((p), (v), memory_order_seq_cst)
#define atomic_fetch_or(p, v) __c11_atomic_fetch_or((p), (v), memory_order_seq_cst)
#define atomic_fetch_xor(p, v) __c11_atomic_fetch_xor((p), (v), memory_order_seq_cst)
#define atomic_flag_test_and_set(p) atomic_exchange((p), 1)
#define atomic_flag_test_and_set_explicit(p, o) __c11_atomic_exchange((p), 1, (o))
#define atomic_flag_clear(p) atomic_store((p), 0)
#define atomic_flag_clear_explicit(p, o) __c11_atomic_store((p), 0, (o))

#endif
