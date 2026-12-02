declare void @effect()

define i32 @tick(i32 %input) {
entry:
  %choice = and i32 %input, 15
  %is_first = icmp eq i32 %choice, 3
  %is_other = icmp ne i32 %choice, 7
  %value = select i1 %is_first, i32 31, i32 %input
  call void @effect()
  %result = select i1 %is_other, i32 %value, i32 42
  br label %join

join:
  ret i32 %result
}
