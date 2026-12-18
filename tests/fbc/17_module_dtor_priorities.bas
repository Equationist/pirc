' Regression test for module CONSTRUCTOR/DESTRUCTOR execution on Darwin/macOS and priority ordering.

Sub ctor_default() Constructor
    Print "ctor:default"
End Sub

Sub ctor_200() Constructor 200
    Print "ctor:200"
End Sub

Sub ctor_101() Constructor 101
    Print "ctor:101"
End Sub

Sub dtor_101() Destructor 101
    Print "dtor:101"
End Sub

Sub dtor_default() Destructor
    Print "dtor:default"
End Sub

Sub dtor_200() Destructor 200
    Print "dtor:200"
End Sub

Print "main"
