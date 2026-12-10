define i8* @walk(i1 %again, i8* %p) {
entry:
  br i1 %again, label %recurse, label %direct
recurse:
  %nested = call i8* @walk(i1 false, i8* %p)
  br label %loop
direct:
  br label %loop
loop:
  %selected = phi i8* [ %nested, %recurse ], [ %p, %direct ], [ %selected, %loop ]
  br i1 %again, label %loop, label %exit
exit:
  ret i8* %selected
}

define i32 @main(i32 %argc) {
entry:
  %flag = icmp eq i32 %argc, 2
  %local = alloca i8
  br i1 %flag, label %positive, label %negative
positive:
  %first = call i8* @walk(i1 %flag, i8* %local)
  br label %exit
negative:
  %second = call i8* @walk(i1 %flag, i8* null)
  br label %exit
exit:
  %chosen = phi i8* [ %first, %positive ], [ %second, %negative ]
  %is_null = icmp eq i8* %chosen, null
  %result = zext i1 %is_null to i32
  ret i32 %result
}
