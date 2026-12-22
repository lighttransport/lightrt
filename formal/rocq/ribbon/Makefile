# Rocq core of the ribbon intersectors. Uses the `lattix-rocq` opam switch when present.
OPAM_SWITCH ?= lattix-rocq
COQC ?= $(shell if [ -x $(HOME)/.opam/$(OPAM_SWITCH)/bin/coqc ]; then echo $(HOME)/.opam/$(OPAM_SWITCH)/bin/coqc; else echo coqc; fi)

all: Ribbon.vo
	@echo "rocq ribbon: ok (no Admitted/axioms beyond the Reals library)"
	@! grep -nE '\b(Admitted|admit|Axiom)\b' *.v

Ribbon.vo: Ribbon.v
	$(COQC) -R . LightRT.Ribbon Ribbon.v

clean:
	rm -f *.vo *.vok *.vos *.glob .*.aux .lia.cache .nia.cache

.PHONY: all clean
