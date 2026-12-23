# SPDX-License-Identifier: GPL-2.0-only
# aurora-sep-luks: LUKS2 volumes with a Secure Enclave key and ANS encryption.
#   make            build the tool
#   make check      test it with a pretend kernel; needs no Mac and no root
#   make install    into $(DESTDIR)$(sbindir)
prefix ?= /usr
sbindir ?= $(prefix)/bin
CFLAGS ?= -O2 -g
PKG_CONFIG ?= pkg-config
PYTHON ?= python3
PKGS := libcryptsetup json-c libcrypto blkid
UAPI := ../../../include/uapi/linux/apple-sep-ans.h

# Only this one header is the kernel's; the rest of its UAPI is the system's.
all_cflags = -std=gnu11 -Wall -Wextra -Wshadow -Wstrict-prototypes -D_GNU_SOURCE \
	-D_FORTIFY_SOURCE=2 -fstack-protector-strong -Iinclude $(CFLAGS) $(CPPFLAGS)
tool := aurora-sep-luks.c header.c record.c
headers := header.h kernel.h record.h include/linux/apple-sep-ans.h

all: aurora-sep-luks

include/linux/apple-sep-ans.h: $(UAPI)
	mkdir -p $(@D)
	cp $< $@

aurora-sep-luks: $(tool) kernel.c $(headers)
	$(CC) $(all_cflags) $(shell $(PKG_CONFIG) --cflags $(PKGS) devmapper) -o $@ \
		$(tool) kernel.c $(LDFLAGS) $(shell $(PKG_CONFIG) --libs $(PKGS) devmapper)

tests/aurora-sep-luks-mock: $(tool) tests/mock-kernel.c $(headers)
	$(CC) $(all_cflags) -I. $(shell $(PKG_CONFIG) --cflags $(PKGS)) -o $@ \
		$(tool) tests/mock-kernel.c $(LDFLAGS) $(shell $(PKG_CONFIG) --libs $(PKGS))

check: tests/aurora-sep-luks-mock
	$(PYTHON) -m unittest discover -s tests -v

install: aurora-sep-luks
	install -Dm755 aurora-sep-luks $(DESTDIR)$(sbindir)/aurora-sep-luks

clean:
	rm -rf aurora-sep-luks tests/aurora-sep-luks-mock tests/__pycache__ include

.PHONY: all check clean install
