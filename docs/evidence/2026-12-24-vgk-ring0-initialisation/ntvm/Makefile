# ntvm builds on the host. The probe driver is a Windows PE and is built with
# MinGW from the Proton SDK container (see build-probe.sh).
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-missing-field-initializers
ntvm: ntvm.c
	$(CC) $(CFLAGS) -o $@ $<
clean:
	rm -f ntvm
.PHONY: clean
