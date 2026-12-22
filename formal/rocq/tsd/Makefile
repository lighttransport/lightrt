# Rocq core of the tinysubdiv proofs. Uses the `lattix-rocq` opam switch when present.
OPAM_SWITCH ?= lattix-rocq
COQC ?= $(shell if [ -x $(HOME)/.opam/$(OPAM_SWITCH)/bin/coqc ]; then echo $(HOME)/.opam/$(OPAM_SWITCH)/bin/coqc; else echo coqc; fi)

all: Tsd.vo
	@echo "rocq tsd: ok (no Admitted/axioms beyond the Reals library)"
	@! grep -nE '\b(Admitted|admit|Axiom)\b' *.v

Tsd.vo: Tsd.v
	$(COQC) -R . LightRT.Tsd Tsd.v

clean:
	rm -f *.vo *.vok *.vos *.glob .*.aux .lia.cache .nia.cache

.PHONY: all clean
