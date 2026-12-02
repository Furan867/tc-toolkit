define i8 @retain_cross_block_producers(i8 %input, i1 %condition) {
entry:
  %low = and i8 %input, 1
  %high = and i8 %input, -2
  br i1 %condition, label %pack, label %low_only
pack:
  %joined = or i8 %low, %high
  ret i8 %joined
low_only:
  ret i8 %low
}
