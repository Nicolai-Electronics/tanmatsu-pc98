# fuzz - random differential fuzzer for the fast interpreter path (see NOTES.md, fuzz.c)
#
#   make                       build $(O)/fuzz from the work tree (../../../components/np2)
#   make O=<dir> NP2=<np2 dir> another core (e.g. a private copy with a planted bug)
#
# It is hostsim with fuzz/fuzz.c in place of fastfuzz.c: the source lists, flags and objects are those of
# ../Makefile (nothing there is changed). -z now: no lazy binding (the GOT is not written during a test);
# --wrap=exit: an exit() inside a test (ide_panic ...) is reported instead of ending the run.
FUZZ := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
HS   := $(abspath $(FUZZ)/..)
O    ?= $(abspath $(FUZZ)/../../../build-fuzz)
NP2  ?= $(abspath $(HS)/../../components/np2)

.PHONY: all clean
all:
	$(MAKE) -C $(HS) O=$(O) NP2=$(NP2) \
	    HOST_SRCS="hostsim.c host_port.c host_vfs.c hooks.c state.c idiomverify.c fuzz/fuzz.c" \
	    EXTRA_LDFLAGS="-Wl,-z,now -Wl,--wrap=exit"
	cp $(O)/hostsim $(O)/fuzz
clean:
	$(MAKE) -C $(HS) O=$(O) NP2=$(NP2) clean
	rm -f $(O)/fuzz
