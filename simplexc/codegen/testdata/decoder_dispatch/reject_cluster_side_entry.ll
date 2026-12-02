define i32 @reject_cluster_side_entry(i32 %input, i1 %enter, i1 %path, ptr %state) {
entry:
  br i1 %enter, label %decode, label %shared

decode:
  %wide = and i32 %input, 13
  %narrow = and i32 %input, 9
  %exact = icmp eq i32 %wide, 9
  %group = icmp eq i32 %narrow, 9
  %selected = select i1 %exact, i32 %input, i32 42
  %result = select i1 %group, i32 %selected, i32 24
  store volatile i32 %result, ptr %state, align 4
  br i1 %path, label %shared, label %aside

shared:
  br label %join

aside:
  br label %join

join:
  ret i32 %input
}
