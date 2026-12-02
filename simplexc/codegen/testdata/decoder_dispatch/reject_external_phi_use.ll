define i32 @tick(i32 %input, i1 %repeat, ptr %state) {
entry:
  %choice = and i32 %input, 15
  %is_first = icmp eq i32 %choice, 3
  %is_other = icmp ne i32 %choice, 7
  %value = select i1 %is_first, i32 31, i32 %input
  %result = select i1 %is_other, i32 %value, i32 42
  br label %join

join:
  %out = phi i32 [ %result, %entry ], [ %result, %backedge ]
  store volatile i32 %out, ptr %state, align 4
  br i1 %repeat, label %backedge, label %done

backedge:
  br label %join

done:
  ret i32 %out
}
