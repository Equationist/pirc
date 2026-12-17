' Test 11: Runtime ON ERROR GOTO / RESUME NEXT (pure-PIR label-token switch) and fblite GOSUB/RETURN
#lang "fblite"
option gosub

dim as integer log_err = 0
dim as integer reached_after = 0

on error goto err_handler
error 17
reached_after = 1
on error goto 0
goto done_err

err_handler:
log_err = err
resume next

done_err:
print "err="; log_err; " after="; reached_after

' GOSUB / RETURN (uses setjmp/longjmp under C/PIR backend)
dim as integer gacc = 0
gosub add_ten
gosub add_ten
print "gosub="; gacc
goto finished

add_ten:
gacc += 10
return

finished:
print "ok"
