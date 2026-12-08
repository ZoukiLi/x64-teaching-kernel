#pragma once

#include "am/am.hpp"

namespace pmm {

void init(am::Memory memory);
void* allocate(unsigned order);
void release(void* page);
void retain(void* page);
unsigned references(void* page);
size_t free_pages();
void* zero_page();
void clear_page(void* page);
void selftest();
void* allocate_object(size_t bytes, size_t alignment);
void release_object(void* object, size_t bytes, size_t alignment);
void reclaim_empty_slabs();

} // namespace pmm
