declare i32 @llvm.umin.i32(i32, i32)

define i32 @tick(i32 %input, ptr %state, i1 %stop) {
entry:
  br label %start

start:
  %carry = phi i32 [ %input, %entry ], [ %data, %latch ]
  %choice = and i32 %carry, 15
  %is_first = icmp eq i32 %choice, 3
  br i1 %is_first, label %update, label %choose

update:
  %old = load volatile i32, ptr %state, align 4
  %added = add i32 %old, 2
  %changed = call i32 @llvm.umin.i32(i32 %added, i32 1234)
  store volatile i32 %changed, ptr %state, align 4
  br label %choose

choose:
  %data = phi i32 [ %carry, %start ], [ %changed, %update ]
  %is_other = icmp ne i32 %choice, 7
  %result = select i1 %is_other, i32 %data, i32 42
  br label %join

join:
  %out = phi i32 [ %result, %choose ]
  br i1 %stop, label %done, label %latch

latch:
  br label %start

done:
  ret i32 %out
}
