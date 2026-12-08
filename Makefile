# BrewCore build
#   make host        build host simulation + run unit tests (Linux/macOS)
#   make qnx         cross-compile for QNX SDP 8.0 (source qnxsdp-env.sh first)
#   make qnx ARCH=aarch64le   for Raspberry Pi 4 / other ARM targets
ARCH   ?= x86_64
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LIB     = lib/brew.c
QNXBIN  = build/qnx-$(ARCH)

.PHONY: all host test qnx clean embed
all: host

embed:
	python3 tools/embed.py

host: build/host/brewweb build/host/test_brew
	./build/host/test_brew

test: build/host/test_brew
	./build/host/test_brew

build/host/test_brew: tests/test_brew.c $(LIB) lib/brew.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ tests/test_brew.c $(LIB) -lm

build/host/brewweb: src/brewweb.c src/backend_host.c $(LIB) src/web_index.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ src/brewweb.c src/backend_host.c $(LIB) -lm -lpthread

# ---------------------------------------------------------------- QNX
ifeq ($(ARCH),aarch64le)
QCC = qcc -Vgcc_ntoaarch64le
else
QCC = qcc -Vgcc_ntox86_64
endif
QCFLAGS = -O2 -Wall -std=gnu11 -D_QNX_SOURCE

qnx: $(QNXBIN)/brewsim $(QNXBIN)/brewctl $(QNXBIN)/brewsafety $(QNXBIN)/brewsup $(QNXBIN)/brewweb $(QNXBIN)/brewtest

$(QNXBIN)/brewsim: src/brewsim.c $(LIB)
	@mkdir -p $(@D)
	$(QCC) $(QCFLAGS) -o $@ $^ -lm
$(QNXBIN)/brewctl: src/brewctl.c $(LIB)
	@mkdir -p $(@D)
	$(QCC) $(QCFLAGS) -o $@ $^ -lm
$(QNXBIN)/brewsafety: src/brewsafety.c
	@mkdir -p $(@D)
	$(QCC) $(QCFLAGS) -o $@ $^ -lm -lslog2
$(QNXBIN)/brewsup: src/brewsup.c
	@mkdir -p $(@D)
	$(QCC) $(QCFLAGS) -o $@ $^
$(QNXBIN)/brewweb: src/brewweb.c src/backend_qnx.c $(LIB) src/web_index.h
	@mkdir -p $(@D)
	$(QCC) $(QCFLAGS) -o $@ src/brewweb.c src/backend_qnx.c $(LIB) -lm -lsocket
$(QNXBIN)/brewtest: tests/test_brew.c $(LIB)
	@mkdir -p $(@D)
	$(QCC) $(QCFLAGS) -o $@ $^ -lm

clean:
	rm -rf build
