define i8 @equal_cost_blend(i8 %a, i8 %b) {
entry:
  %low = and i8 %a, 15
  %high = and i8 %b, -16
  %joined = or i8 %low, %high
  ret i8 %joined
}
