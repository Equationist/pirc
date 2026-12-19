C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: Netlib FFTPACK (mixed-radix 2/3/4/5 complex & real FFT)
      PROGRAM BFFTP
      IMPLICIT NONE
      INTEGER NMAX, NSAMP, I, R, S, K, N, L
      PARAMETER (NMAX = 1024, NSAMP = 5)
      COMPLEX C(NMAX)
      REAL RBUF(NMAX), WSAVEC(4*NMAX + 15), WSAVER(2*NMAX + 15)
      INTEGER LENS(5)
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS
      DOUBLE PRECISION F77CLK, CHKSUM
      EXTERNAL F77CLK, CFFTI, CFFTF, CFFTB, RFFTI, RFFTF, RFFTB

      LENS(1) = 256
      LENS(2) = 360
      LENS(3) = 512
      LENS(4) = 720
      LENS(5) = 1024

      DO 100 S = 0, NSAMP
         T0 = F77CLK()
         CHKSUM = 0.0D0
         DO 80 L = 1, 5
            N = LENS(L)
            CALL CFFTI(N, WSAVEC)
            CALL RFFTI(N, WSAVER)
            DO 20 I = 1, N
               C(I) = CMPLX(SIN(REAL(I)*0.13E0), COS(REAL(I)*0.07E0))
               RBUF(I) = SIN(REAL(I)*0.11E0) + 0.5E0*COS(REAL(I)*0.29E0)
   20       CONTINUE
            DO 40 R = 1, 120
               CALL CFFTF(N, C, WSAVEC)
               CALL CFFTB(N, C, WSAVEC)
               DO 30 I = 1, N
                  C(I) = C(I) / REAL(N)
   30          CONTINUE
               CALL RFFTF(N, RBUF, WSAVER)
               CALL RFFTB(N, RBUF, WSAVER)
               DO 35 I = 1, N
                  RBUF(I) = RBUF(I) / REAL(N)
   35          CONTINUE
   40       CONTINUE
            DO 50 I = 1, N
               CHKSUM = CHKSUM + DBLE(REAL(C(I))) + DBLE(AIMAG(C(I)))
     $                  + DBLE(RBUF(I))
   50       CONTINUE
   80    CONTINUE
         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  100 CONTINUE

      DO 140 I = 2, NSAMP
         TMP = TIMES(I)
         K = I - 1
  130    IF (K .GE. 1) THEN
            IF (TIMES(K) .GT. TMP) THEN
               TIMES(K+1) = TIMES(K)
               K = K - 1
               GOTO 130
            END IF
         END IF
         TIMES(K+1) = TMP
  140 CONTINUE
      MEDMS = TIMES((NSAMP + 1) / 2)
      MINMS = TIMES(1)

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM * 100.0D0)
  900 FORMAT('BENCH=f77_fftpack MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
