define i32 @clustered_tick(i32 %input, ptr %state, i32 %steps) {
entry:
  br label %start

start:
  %carry = phi i32 [ %input, %entry ], [ %data, %latch ]
  %remaining = phi i32 [ %steps, %entry ], [ %next, %latch ]
  %wide = and i32 %carry, 13
  %exact = icmp eq i32 9, %wide
  br i1 %exact, label %update, label %choose

update:
  %old = load volatile i32, ptr %state, align 4
  %bounded = call i32 @llvm.umin.i32(i32 %old, i32 -1)
  %changed = add i32 %bounded, 2
  store volatile i32 %changed, ptr %state, align 4
  br label %choose

choose:
  %data = phi i32 [ %carry, %start ], [ %changed, %update ]
  %narrow = and i32 9, %carry
  %different = icmp ne i32 %narrow, 1
  %group = icmp eq i32 %narrow, 9
  %selected = select i1 %different, i32 %data, i32 42
  %result = select i1 %group, i32 %selected, i32 24
  br label %join

join:
  %out = phi i32 [ %result, %choose ]
  %next = sub i32 %remaining, 1
  %stop = icmp eq i32 %next, 0
  br i1 %stop, label %done, label %latch

latch:
  br label %start

done:
  ret i32 %out
}

declare i32 @llvm.umin.i32(i32, i32)
