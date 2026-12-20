C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Minimal portable SLATEC error-handler stubs (XERMSG/XERCLR/XGETF/XSETF)
C     for Netlib SLATEC FNLIB special function benchmarks.
      SUBROUTINE XERMSG(LIBRAR, SUBROU, MESSG, NERR, LEVEL)
      CHARACTER*(*) LIBRAR, SUBROU, MESSG
      INTEGER NERR, LEVEL
      IF (LEVEL .GE. 2) STOP 1
      RETURN
      END

      SUBROUTINE XERCLR
      RETURN
      END

      SUBROUTINE XGETF(KONTRL)
      INTEGER KONTRL
      KONTRL = 0
      RETURN
      END

      SUBROUTINE XSETF(KONTRL)
      INTEGER KONTRL
      RETURN
      END
