PROGS := smolmqtt_test smolmqtt_pub smolmqtt_sub serial2mqtt mqtt2pty file2mqtt mqttfile gpio2mqtt beacon

# The helpers come from smolutils (config.h and inc/*.h). Pass SMOLUTILSDIR
# with a checkout; a sibling directory is the default.
SMOLUTILSDIR ?= ../smolutils
ifeq ($(wildcard $(SMOLUTILSDIR)/config.h),)
$(warning Pass SMOLUTILSDIR=<path to a smolutils checkout>; $(SMOLUTILSDIR)/config.h is not there)
endif

HEADERS += smolmqtt.h filemqtt.h base64.h
HEADERS += $(SMOLUTILSDIR)/config.h $(wildcard $(SMOLUTILSDIR)/inc/*.h)

# Both builds come out of smolcommon.mk, which is a copy of smolutils' one --
# keep the two in sync. SMOL_ARCH picks a target and it will say what else that
# wants: NOLIBCDIR, NOLIBCEXTDIR and CROSS_COMPILE. Upstream nolibc cannot self
# relocate yet, so pass NOPIE=1 with those.
include smolcommon.mk

# Both compilers have to find smolutils' inc/; appended after the include so
# the libc side's defaults stay as smolcommon.mk has them. smolutils is
# -isystem on the libc side: its helpers are written against nolibc and have
# never been built against a libc, so what -Wall -Wextra say about them there
# is not ours to clean up.
COPTS += -I$(SMOLUTILSDIR)
LIBC_COPTS += -isystem $(SMOLUTILSDIR)

# nolibc's sh entry point reaches _start_c with bsr, whose displacement is
# 12 bits, and LTO is free to lay the two out further apart than that:
#
#   Error: displacement to defined symbol _start_c overflows 12-bit field
#
# serial2mqtt is big enough for it to happen, so sh builds without LTO until
# nolibc reaches _start_c some other way.
ifneq ($(filter $(SMOL_ARCH),sh3 sh4),)
COPTS := $(filter-out -flto,$(COPTS))
endif

# smolmqtt.h's keepalive is opt-in; KEEPALIVE=<seconds> turns it on for the
# programs that can use it, which is only file2mqtt. The ping goes out from
# inside a blocking read, and file2mqtt is the one program here that waits
# for the broker in smolmqtt_poll(). mqtt2pty and serial2mqtt wait in their
# own poll() with no timeout, so they would declare a keepalive, never ping,
# and be dropped by the broker after a window and a half of quiet. beacon
# spends most of its life not reading at all and sets its own timeouts.
KEEPALIVE_PROGS := file2mqtt
ifdef KEEPALIVE
$(addsuffix .libc.elf.dbg,$(KEEPALIVE_PROGS)): \
	LIBC_COPTS += -DSMOLMQTT_KEEPALIVE=$(KEEPALIVE)
endif

LIBC_ELFS := $(addsuffix .libc.elf,$(PROGS))

all: $(LIBC_ELFS)

# Installing the libc build, for a package or straight onto a machine. The
# static builds are not installed: they exist to be put in a rootfs tarball,
# which rootfs.tarwak.json already describes.
prefix ?= /usr
bindir ?= $(prefix)/bin
userunitdir ?= $(prefix)/lib/systemd/user
docdir ?= $(prefix)/share/doc/smolmqtt

# Which of the two libc builds lands in bindir: the stripped one, unless a
# packager wants the symbols kept so its own strip can file them away.
INSTALL_SUFFIX ?= .libc.elf

install: $(LIBC_ELFS)
	$(MSG) INSTALL $(DESTDIR)$(bindir)
	$(Q)install -d $(DESTDIR)$(bindir)
	$(Q)for p in $(PROGS); do \
		install -m 0755 $$p$(INSTALL_SUFFIX) \
			$(DESTDIR)$(bindir)/$$p || exit 1; \
	done
	$(MSG) INSTALL $(DESTDIR)$(userunitdir)
	$(Q)install -d $(DESTDIR)$(userunitdir)
	$(Q)install -m 0644 'systemd/file2mqtt@.service' $(DESTDIR)$(userunitdir)/
	$(Q)install -d $(DESTDIR)$(docdir)/examples
	$(Q)install -m 0644 systemd/file2mqtt.conf.example \
		$(DESTDIR)$(docdir)/examples/

# The Debian package, with debian/rules exactly as it is. dpkg-buildpackage
# puts the .deb, .buildinfo and .changes in the directory above this one --
# it has no option to put them anywhere else -- and runs `debian/rules
# clean` first, which takes the libc builds here with it.
#
# The smolutils checkout is handed over as an absolute path, since the
# package is built from debian/rules and not from here. Everything else this
# make was given is not: MAKEFLAGS would carry command line variables into
# the inner make, where they override what debian/rules sets (a KEEPALIVE=
# here would replace the package's own), and the package should come out the
# same however this target was invoked.
.PHONY: deb
deb:
	$(MSG) DEB ../smolmqtt_*.deb
	$(Q)env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL \
		SMOLUTILSDIR=$(abspath $(SMOLUTILSDIR)) \
		dpkg-buildpackage -b -us -uc

ifdef SMOL_ARCH
ELFS := $(addsuffix .$(SMOL_SUFFIX).elf,$(PROGS))

ifdef KEEPALIVE
$(addsuffix .$(SMOL_SUFFIX).elf.dbg,$(KEEPALIVE_PROGS)): \
	COPTS += -DSMOLMQTT_KEEPALIVE=$(KEEPALIVE)
endif

TARBALL := smolmqtt.$(SMOL_SUFFIX).tar

all: $(ELFS)

# A rootfs tarball, laid out by rootfs.tarwak.json. Pass TARWAK=<path to the
# tarwak binary>.
ifdef TARWAK
all: $(TARBALL)

$(TARBALL): rootfs.tarwak.json $(ELFS)
	$(MSG) TARWAK $@
	$(Q)$(TARWAK) -i $< -o $@ -b ./ -p "%s.$(SMOL_SUFFIX).elf"
endif
endif

.PHONY: all clean install
clean:
	$(Q)rm -f .buildmode.* *.elf *.elf.dbg *.tar
