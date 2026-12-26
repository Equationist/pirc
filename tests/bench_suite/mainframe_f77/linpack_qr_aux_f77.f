C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Standard Level-1 BLAS DCOPY and DNRM2 auxiliaries for Netlib LINPACK
C     DQRDC/DQRSL (not present in .upstream/netlib_blas/).
      SUBROUTINE DCOPY (N, DX, INCX, DY, INCY)
      INTEGER N, INCX, INCY, I, IX, IY
      DOUBLE PRECISION DX(1), DY(1)
      IF (N .LE. 0) RETURN
      IF (INCX .EQ. 1 .AND. INCY .EQ. 1) THEN
         DO 10 I = 1, N
            DY(I) = DX(I)
   10    CONTINUE
      ELSE
         IX = 1
         IY = 1
         IF (INCX .LT. 0) IX = (-N + 1) * INCX + 1
         IF (INCY .LT. 0) IY = (-N + 1) * INCY + 1
         DO 20 I = 1, N
            DY(IY) = DX(IX)
            IX = IX + INCX
            IY = IY + INCY
   20    CONTINUE
      END IF
      RETURN
      END

      DOUBLE PRECISION FUNCTION DNRM2 (N, X, INCX)
      INTEGER N, INCX, IX, I
      DOUBLE PRECISION X(1), SCALE, SSQ, ABSXI
      IF (N .LT. 1 .OR. INCX .LT. 1) THEN
         DNRM2 = 0.0D0
      ELSE IF (N .EQ. 1) THEN
         DNRM2 = DABS(X(1))
      ELSE
         SCALE = 0.0D0
         SSQ = 1.0D0
         IX = 1
         DO 10 I = 1, N
            IF (X(IX) .NE. 0.0D0) THEN
               ABSXI = DABS(X(IX))
               IF (SCALE .LT. ABSXI) THEN
                  SSQ = 1.0D0 + SSQ * (SCALE / ABSXI)**2
                  SCALE = ABSXI
               ELSE
                  SSQ = SSQ + (ABSXI / SCALE)**2
               END IF
            END IF
            IX = IX + INCX
   10    CONTINUE
         DNRM2 = SCALE * DSQRT(SSQ)
      END IF
      RETURN
      END
