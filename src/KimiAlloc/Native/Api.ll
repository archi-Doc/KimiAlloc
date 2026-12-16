; The copied implementation requires a size in [0, isize.max] and a live non-null block.
define dllexport ptr @kimi_alloc(i64 %bytes) {
entry:
  %invalid = icmp slt i64 %bytes, 0
  br i1 %invalid, label %failed, label %allocate
failed:
  ret ptr null
allocate:
  %block = call ptr @__kimi_heap_allocate(i64 %bytes)
  ret ptr %block
}

define dllexport i64 @kimi_free(ptr %block) {
entry:
  %empty = icmp eq ptr %block, null
  br i1 %empty, label %done, label %release
done:
  ret i64 -1
release:
  %result = call i64 @__kimi_heap_release(ptr %block)
  ret i64 %result
}
