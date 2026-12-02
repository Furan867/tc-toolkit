define i32 @reject_cluster_large_bit_union(i32 %input) {
entry:
  %wide = and i32 %input, 127
  %shifted = and i32 %input, 254
  %low = icmp eq i32 %wide, 19
  %high = icmp ne i32 %shifted, 22
  %x = select i1 %low, i32 %input, i32 42
  %out = select i1 %high, i32 %x, i32 24
  br label %join

join:
  ret i32 %out
}

define i32 @reject_cluster_many_case_keys(i32 %input) {
entry:
  %wide = and i32 %input, 127
  %narrow = and i32 %input, 3
  %exact = icmp eq i32 %wide, 19
  %group = icmp eq i32 %narrow, 0
  %x = select i1 %exact, i32 %input, i32 42
  %out = select i1 %group, i32 %x, i32 24
  br label %join

join:
  ret i32 %out
}
