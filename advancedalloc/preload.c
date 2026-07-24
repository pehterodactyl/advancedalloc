#include <stddef.h>
#include "allocator.h"

void *malloc(size_t size) {
  if (!regions) { 
    mm_init();
  }
  return my_malloc(size);
}

void free(void* ptr) {
  my_free(ptr);
}

void *calloc(size_t n, size_t size) {
  if (!regions) {
    mm_init();
  }
  return my_calloc(n, size);
}

void *realloc(void *ptr, size_t size) {
  if (!regions) {
    mm_init();
  }
  return my_realloc(ptr, size);
}
