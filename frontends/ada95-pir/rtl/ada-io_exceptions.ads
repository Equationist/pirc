-- ISO/IEC 8652:1995 A.13
package Ada.IO_Exceptions is
   pragma Pure (Ada.IO_Exceptions);

   Status_Error : exception;
   Mode_Error   : exception;
   Name_Error   : exception;
   Use_Error    : exception;
   Device_Error : exception;
   End_Error    : exception;
   Data_Error   : exception;
   Layout_Error : exception;
end Ada.IO_Exceptions;
