; Windows x64 page layer from Kimigayo's WindowsPlatform.ll.in.
target triple = "x86_64-pc-windows-msvc"

declare dllimport i32 @GetLastError()
declare dllimport ptr @VirtualAlloc(ptr, i64, i32, i32)
declare dllimport i32 @VirtualFree(ptr, i64, i32)

define internal ptr @__kimi_pages(i64 %bytes) {
entry:
  %pages = call ptr @VirtualAlloc(ptr null, i64 %bytes, i32 12288, i32 4)
  ret ptr %pages
}

define internal i64 @__kimi_release_pages(ptr %pages, i64 %bytes) {
entry:
  %released = call i32 @VirtualFree(ptr %pages, i64 0, i32 32768)
  %failed = icmp eq i32 %released, 0
  br i1 %failed, label %failure, label %done
failure:
  %error = call i32 @GetLastError()
  %error64 = zext i32 %error to i64
  ret i64 %error64
done:
  ret i64 -1
}
