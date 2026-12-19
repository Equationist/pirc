C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Mainframe F77 Benchmark: NCAR Shallow-Water 2D Atmospheric PDE Stencil
C     (Sadourny 1975 / Swarztrauber finite-difference weather model with
C     periodic boundaries, leapfrog integration, and Asselin time filter).
      PROGRAM BSHAL
      IMPLICIT NONE
      INTEGER M, N, MP1, NP1, ITMAX, NSAMP, S, NCYCLE, I, J, K
      PARAMETER (M = 64, N = 64, MP1 = M + 1, NP1 = N + 1)
      PARAMETER (ITMAX = 500, NSAMP = 5)
      DOUBLE PRECISION U(MP1,NP1), V(MP1,NP1), P(MP1,NP1)
      DOUBLE PRECISION UNEW(MP1,NP1), VNEW(MP1,NP1), PNEW(MP1,NP1)
      DOUBLE PRECISION UOLD(MP1,NP1), VOLD(MP1,NP1), POLD(MP1,NP1)
      DOUBLE PRECISION CU(MP1,NP1), CV(MP1,NP1), Z(MP1,NP1), H(MP1,NP1)
      DOUBLE PRECISION PSI(MP1,NP1)
      DOUBLE PRECISION DT, TDT, DX, DY, A, ALPHA, EL, PI, TPI
      DOUBLE PRECISION DI, DJ, PCF, FSDX, FSDY, TDTS8, TDTSDX, TDTSDY
      DOUBLE PRECISION CHKSUM
      DOUBLE PRECISION T0, T1, TIMES(NSAMP), TMP, MEDMS, MINMS, F77CLK
      EXTERNAL F77CLK

      DT    = 90.0D0
      DX    = 1.0D5
      DY    = 1.0D5
      A     = 1.0D6
      ALPHA = 0.001D0
      EL    = DBLE(N) * DX
      PI    = 4.0D0 * DATAN(1.0D0)
      TPI   = PI + PI
      DI    = TPI / DBLE(M)
      DJ    = TPI / DBLE(N)
      PCF   = PI * PI * A * A / (EL * EL)
      FSDX  = 4.0D0 / DX
      FSDY  = 4.0D0 / DY

      DO 200 S = 0, NSAMP
         T0 = F77CLK()

C        Initial streamfunction and velocity/pressure fields
         DO 20 J = 1, NP1
            DO 10 I = 1, MP1
               PSI(I,J) = A * DSIN((DBLE(I) - 0.5D0) * DI)
     $                      * DSIN((DBLE(J) - 0.5D0) * DJ)
               P(I,J) = PCF * (DCOS(2.0D0 * DBLE(I - 1) * DI)
     $                       + DCOS(2.0D0 * DBLE(J - 1) * DJ)) + 5.0D4
   10       CONTINUE
   20    CONTINUE

         DO 40 J = 1, N
            DO 30 I = 1, M
               U(I+1,J) = -(PSI(I+1,J+1) - PSI(I+1,J)) / DY
               V(I,J+1) =  (PSI(I+1,J+1) - PSI(I,J+1)) / DX
   30       CONTINUE
   40    CONTINUE

         DO 50 J = 1, N
            U(1,J)   = U(M+1,J)
            V(M+1,J+1) = V(1,J+1)
   50    CONTINUE
         DO 55 I = 1, M
            U(I+1,N+1) = U(I+1,1)
            V(I,1)     = V(I,N+1)
   55    CONTINUE
         U(1,N+1) = U(M+1,1)
         V(M+1,1) = V(1,N+1)

         DO 65 J = 1, NP1
            DO 60 I = 1, MP1
               UOLD(I,J) = U(I,J)
               VOLD(I,J) = V(I,J)
               POLD(I,J) = P(I,J)
   60       CONTINUE
   65    CONTINUE

         TDT = DT
         DO 180 NCYCLE = 1, ITMAX
C           CALC1: mass fluxes, potential vorticity, Bernoulli head
            DO 80 J = 1, N
               DO 70 I = 1, M
                  CU(I+1,J) = 0.5D0 * (P(I+1,J) + P(I,J)) * U(I+1,J)
                  CV(I,J+1) = 0.5D0 * (P(I,J+1) + P(I,J)) * V(I,J+1)
                  Z(I+1,J+1) = (FSDX * (V(I+1,J+1) - V(I,J+1))
     $                        - FSDY * (U(I+1,J+1) - U(I+1,J)))
     $                / (P(I,J) + P(I+1,J) + P(I+1,J+1) + P(I,J+1))
                  H(I,J) = P(I,J) + 0.25D0 * (
     $                U(I+1,J)*U(I+1,J) + U(I,J)*U(I,J)
     $              + V(I,J+1)*V(I,J+1) + V(I,J)*V(I,J))
   70          CONTINUE
   80       CONTINUE

            DO 85 J = 1, N
               CU(1,J)   = CU(M+1,J)
               CV(M+1,J+1) = CV(1,J+1)
               Z(1,J+1)  = Z(M+1,J+1)
               H(M+1,J)  = H(1,J)
   85       CONTINUE
            DO 90 I = 1, M
               CU(I+1,N+1) = CU(I+1,1)
               CV(I,1)     = CV(I,N+1)
               Z(I+1,1)    = Z(I+1,N+1)
               H(I,N+1)    = H(I,1)
   90       CONTINUE
            CU(1,N+1) = CU(M+1,1)
            CV(M+1,1) = CV(1,N+1)
            Z(1,1)    = Z(M+1,N+1)
            H(M+1,N+1) = H(1,1)

C           CALC2: leapfrog update of U, V, P
            TDTS8  = TDT / 8.0D0
            TDTSDX = TDT / DX
            TDTSDY = TDT / DY
            DO 110 J = 1, N
               DO 100 I = 1, M
                  UNEW(I+1,J) = UOLD(I+1,J)
     $                + TDTS8 * (Z(I+1,J+1) + Z(I+1,J))
     $                * (CV(I+1,J+1) + CV(I,J+1) + CV(I,J) + CV(I+1,J))
     $                - TDTSDX * (H(I+1,J) - H(I,J))
                  VNEW(I,J+1) = VOLD(I,J+1)
     $                - TDTS8 * (Z(I+1,J+1) + Z(I,J+1))
     $                * (CU(I+1,J+1) + CU(I,J+1) + CU(I,J) + CU(I+1,J))
     $                - TDTSDY * (H(I,J+1) - H(I,J))
                  PNEW(I,J) = POLD(I,J) - TDTSDX * (CU(I+1,J) - CU(I,J))
     $                - TDTSDY * (CV(I,J+1) - CV(I,J))
  100          CONTINUE
  110       CONTINUE

            DO 115 J = 1, N
               UNEW(1,J)   = UNEW(M+1,J)
               VNEW(M+1,J+1) = VNEW(1,J+1)
               PNEW(M+1,J) = PNEW(1,J)
  115       CONTINUE
            DO 120 I = 1, M
               UNEW(I+1,N+1) = UNEW(I+1,1)
               VNEW(I,1)     = VNEW(I,N+1)
               PNEW(I,N+1)   = PNEW(I,1)
  120       CONTINUE
            UNEW(1,N+1) = UNEW(M+1,1)
            VNEW(M+1,1) = VNEW(1,N+1)
            PNEW(M+1,N+1) = PNEW(1,1)

C           CALC3: Asselin time smoothing filter
            IF (NCYCLE .GT. 1) THEN
               DO 140 J = 1, N
                  DO 130 I = 1, M
                     UOLD(I,J) = U(I,J) + ALPHA *
     $                   (UNEW(I,J) - 2.0D0*U(I,J) + UOLD(I,J))
                     VOLD(I,J) = V(I,J) + ALPHA *
     $                   (VNEW(I,J) - 2.0D0*V(I,J) + VOLD(I,J))
                     POLD(I,J) = P(I,J) + ALPHA *
     $                   (PNEW(I,J) - 2.0D0*P(I,J) + POLD(I,J))
                     U(I,J) = UNEW(I,J)
                     V(I,J) = VNEW(I,J)
                     P(I,J) = PNEW(I,J)
  130             CONTINUE
  140          CONTINUE
            ELSE
               TDT = TDT + TDT
               DO 160 J = 1, NP1
                  DO 150 I = 1, MP1
                     UOLD(I,J) = U(I,J)
                     VOLD(I,J) = V(I,J)
                     POLD(I,J) = P(I,J)
                     U(I,J) = UNEW(I,J)
                     V(I,J) = VNEW(I,J)
                     P(I,J) = PNEW(I,J)
  150             CONTINUE
  160          CONTINUE
            END IF

            DO 165 J = 1, N
               UOLD(M+1,J) = UOLD(1,J)
               VOLD(M+1,J) = VOLD(1,J)
               POLD(M+1,J) = POLD(1,J)
               U(M+1,J)    = U(1,J)
               V(M+1,J)    = V(1,J)
               P(M+1,J)    = P(1,J)
  165       CONTINUE
            DO 170 I = 1, MP1
               UOLD(I,N+1) = UOLD(I,1)
               VOLD(I,N+1) = VOLD(I,1)
               POLD(I,N+1) = POLD(I,1)
               U(I,N+1)    = U(I,1)
               V(I,N+1)    = V(I,1)
               P(I,N+1)    = P(I,1)
  170       CONTINUE
  180    CONTINUE

         CHKSUM = 0.0D0
         DO 195 J = 1, N
            DO 190 I = 1, M
               CHKSUM = CHKSUM + DABS(P(I,J) - 5.0D4) * 1.0D-3
     $                         + DABS(U(I,J)) + DABS(V(I,J))
  190       CONTINUE
  195    CONTINUE

         T1 = F77CLK()
         IF (S .GE. 1) TIMES(S) = (T1 - T0) * 1000.0D0
  200 CONTINUE

      DO 240 I = 2, NSAMP
         TMP = TIMES(I)
         K = I - 1
  230    IF (K .GE. 1) THEN
            IF (TIMES(K) .GT. TMP) THEN
               TIMES(K+1) = TIMES(K)
               K = K - 1
               GOTO 230
            END IF
         END IF
         TIMES(K+1) = TMP
  240 CONTINUE
      MEDMS = TIMES((NSAMP + 1) / 2)
      MINMS = TIMES(1)

      WRITE(*, 900) MEDMS, MINMS, NINT(CHKSUM)
  900 FORMAT('BENCH=f77_shallow MEDIAN_MS=', F10.3, ' MIN_MS=', F10.3,
     $       ' CHK=', I12)
      END
