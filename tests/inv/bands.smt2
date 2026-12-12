; z3 tests/inv/bands.smt2
; Model of band_cols, at and bands_of in panel/arc-panel.c.
; Expected results: sat (old intermediate), unsat (address), unsat (dirty bands).
(set-logic QF_NIA)
(declare-const w Int)
(declare-const h Int)
(declare-const k Int)
(declare-const rev Bool)
(define-fun start () Int (* k 16))
(define-fun end () Int (ite (< w (+ start 16)) w (+ start 16)))
(define-fun xa () Int (ite rev (- w end) start))
(define-fun xb () Int (ite rev (- w start) end))
(define-fun row () Int (* 3 h))
(define-fun base () Int (ite rev (* (- xb 1) row) (- (* (- h 1) 3) (* xa row))))
(assert (and (<= 1 w 2400) (<= 1 h 2400) (<= 0 k) (< start w)))

; The old expression added base directly to band before applying x and y.
(push)
(assert (and (= w 17) (= h 1) (= k 1) (not rev) (< base 0)))
(check-sat)
(get-value (base))
(pop)

; A pixel clipped to the band occupies three bytes inside the rows read.
(push)
(declare-const x Int)
(declare-const y Int)
(assert (and (<= xa x) (< x xb) (<= 0 y) (< y h)))
(define-fun offset () Int
  (+ base (* x (ite rev (- row) row)) (* y (ite rev 3 (- 3)))))
(assert (or (< offset 0) (> (+ offset 3) (* (- end start) row))))
(check-sat)
(pop)

; A dirty interval selects k iff the two half-open intervals intersect.
(declare-const lo Int)
(declare-const hi Int)
(define-fun l () Int (ite (< lo 0) 0 lo))
(define-fun r () Int (ite (> hi w) w hi))
(define-fun k0 () Int (ite (>= l r) 0 (div (ite rev (- w r) l) 16)))
(define-fun k1 () Int (ite (>= l r) 0 (+ 1 (div (- (ite rev (- w l) r) 1) 16))))
(assert (xor (and (<= k0 k) (< k k1)) (and (< lo hi) (< lo xb) (< xa hi))))
(check-sat)
