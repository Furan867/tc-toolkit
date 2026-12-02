define i8 @repack_with_live_lane(i8 %input, ptr %observed) {
entry:
  %low = and i8 %input, 1
  store volatile i8 %low, ptr %observed
  %high = and i8 %input, -2
  %joined = or i8 %low, %high
  ret i8 %joined
}
