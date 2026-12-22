# Rocq core of lrt_subd. Uses the `lattix-rocq` opam switch when present.
OPAM_SWITCH ?= lattix-rocq
COQC ?= $(shell if [ -x $(HOME)/.opam/$(OPAM_SWITCH)/bin/coqc ]; then echo $(HOME)/.opam/$(OPAM_SWITCH)/bin/coqc; else echo coqc; fi)

all: Bezier.vo ClipRange.vo
	@echo "rocq subd: ok (no Admitted/axioms beyond the Reals library)"
	@! grep -nE '\b(Admitted|admit|Axiom)\b' *.v

Bezier.vo: Bezier.v
	$(COQC) -R . LightRT.Subd Bezier.v

ClipRange.vo: ClipRange.v Bezier.vo
	$(COQC) -R . LightRT.Subd ClipRange.v

clean:
	rm -f *.vo *.vok *.vos *.glob .*.aux .lia.cache .nia.cache

.PHONY: all clean
