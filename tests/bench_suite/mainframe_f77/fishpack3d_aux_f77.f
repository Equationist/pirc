C     Copyright (c) 2026 Ummon Karpe
C     SPDX-License-Identifier: MIT
C     Auxiliary F77 routines for Netlib FISHPACK 3D (HW3CRT/POIS3D/POS3D1):
C       TRID   - Thomas tridiagonal solver for POS3D1 Z-direction sweeps
C       SINT1, COSQF1, COSQB1 - link-time symbols referenced by upstream
C                netlib_fftpack_sc/{sint.f,cosqf.f,cosqb.f} (not invoked
C                under periodic/Neumann X,Y boundary conditions).
      SUBROUTINE TRID (MR,A,B,C,Y,D)
      DIMENSION       A(1)       ,B(1)       ,C(1)       ,Y(1)       ,
     1                D(1)
      M = MR
      MM1 = M-1
      Z = 1./B(1)
      D(1) = C(1)*Z
      Y(1) = Y(1)*Z
      DO 101 I=2,MM1
         Z = 1./(B(I)-A(I)*D(I-1))
         D(I) = C(I)*Z
         Y(I) = (Y(I)-A(I)*Y(I-1))*Z
  101 CONTINUE
      Z = B(M)-A(M)*D(MM1)
      IF (Z .NE. 0.) GO TO 102
      Y(M) = 0.
      GO TO 103
  102 Y(M) = (Y(M)-A(M)*Y(MM1))/Z
  103 CONTINUE
      DO 104 IP=1,MM1
         I = M-IP
         Y(I) = Y(I)-D(I)*Y(I+1)
  104 CONTINUE
      RETURN
      END

      SUBROUTINE SINT1 (N,WAR,WAS,XH,X,IFAC)
      DIMENSION WAR(1),WAS(1),XH(1),X(1),IFAC(1)
      STOP 91
      END

      SUBROUTINE COSQF1 (N,X,W,XH)
      DIMENSION X(1),W(1),XH(1)
      STOP 92
      END

      SUBROUTINE COSQB1 (N,X,W,XH)
      DIMENSION X(1),W(1),XH(1)
      STOP 93
      END
