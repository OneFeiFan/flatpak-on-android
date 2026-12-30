NATIVE_DIR ?= build/native
.DEFAULT_GOAL := native
JSON_C_LIBS ?= -ljson-c
PORTAL_CFLAGS ?= $(shell pkg-config --cflags gtk+-3.0 gio-unix-2.0 x11 xscrnsaver json-c)
PORTAL_LIBS ?= $(shell pkg-config --libs gtk+-3.0 gio-unix-2.0 x11 xscrnsaver)
XML_CFLAGS ?= $(shell pkg-config --cflags libxml-2.0)
XML_LIBS ?= $(shell pkg-config --libs libxml-2.0)
ARCHIVE_LIBS ?= -larchive
DL_LIBS ?= -ldl
WARNINGS = -Wall -Wextra -Werror

.PHONY: native native-desktop native-host native-runtime runtime-bundle pack-runtime
native-runtime: native native-host native-desktop $(NATIVE_DIR)/flatpak-compat-gpu-probe $(NATIVE_DIR)/flatpak-compat-media

# The build tree is also a usable single-ABI runtime.
$(NATIVE_DIR)/flatpak-compat-media: $(NATIVE_DIR)/flatpak-compat-host
	install -m 755 "$<" "$@.tmp"
	mv -f "$@.tmp" "$@"

# The outer broker and host may use a different libc from the Linux desktop.
# Use pack-runtime directly with two prebuilt trees for a mixed ABI deployment.
HOST_DIR ?= $(NATIVE_DIR)
BUNDLE ?= build/flatpak-compat-runtime.tar.gz
GUEST_FILES = flatpak-compat-gpu-probe bwrap-shim guest-exec glycin-compat.so qt-tmpfile-compat.so \
              flatpak-compat-desktop flatpak-compat-portal flatpak-compat-spawn
HOST_FILES = flatpak-compat-launch flatpak-compat-broker flatpak-compat-host chroot-host

# The guest copy of flatpak-compat-host is installed as flatpak-compat-media.
.PHONY: native-guest native-static-host
native-guest: $(addprefix $(NATIVE_DIR)/,$(GUEST_FILES)) $(NATIVE_DIR)/flatpak-compat-host
native-static-host:
	$(MAKE) -B NATIVE_DIR="$(HOST_DIR)" LDFLAGS="$(LDFLAGS) -static" \
		ARCHIVE_LIBS="$(ARCHIVE_LIBS) -lz -pthread" $(addprefix $(HOST_DIR)/,$(HOST_FILES))

runtime-bundle: native-runtime
	$(MAKE) pack-runtime

pack-runtime:
	@set -eu; mkdir -p "$(dir $(BUNDLE))"; \
	stage=$$(mktemp -d); trap 'rm -rf -- "$$stage"' EXIT; \
	for file in $(GUEST_FILES); do install -m 755 "$(NATIVE_DIR)/$$file" "$$stage/$$file"; done; \
	for file in $(HOST_FILES); do install -m 755 "$(HOST_DIR)/$$file" "$$stage/$$file"; done; \
	if cmp -s "$(NATIVE_DIR)/flatpak-compat-host" "$$stage/flatpak-compat-host"; then \
	    ln "$$stage/flatpak-compat-host" "$$stage/flatpak-compat-media"; \
	else install -m 755 "$(NATIVE_DIR)/flatpak-compat-host" "$$stage/flatpak-compat-media"; fi; \
	tar -czf "$(BUNDLE).tmp" -C "$$stage" $(GUEST_FILES) $(HOST_FILES) flatpak-compat-media; \
	mv -f "$(BUNDLE).tmp" "$(BUNDLE)"

# Native sources and development checks are separate from the runtime ELF set.
SOURCE_BUNDLE ?= build/flatpak-compat-native-source.tar.gz
# Maintain an explicit source manifest so a local directory cannot leak into an export.
SOURCE_MANIFEST = packaging/source-files.txt
.PHONY: native-source
native-source:
	@set -eu; mkdir -p "$(dir $(SOURCE_BUNDLE))"; \
	tar --no-recursion --verbatim-files-from -czf "$(SOURCE_BUNDLE).tmp" -T "$(SOURCE_MANIFEST)"; \
	tar -dzf "$(SOURCE_BUNDLE).tmp"; mv -f "$(SOURCE_BUNDLE).tmp" "$(SOURCE_BUNDLE)"

.PHONY: check-package
check-package: runtime-bundle
	bash tests/check-package.sh "$(BUNDLE)"

.PHONY: check-native-launch
check-native-launch: native-runtime $(NATIVE_DIR)/native-launch-check
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-launch-check.sh

$(NATIVE_DIR)/native-launch-check: tests/native-launch-check.cc $(LAUNCH_HEADERS) | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -pthread -o "$@" "$<"

.PHONY: check-native-tools
check-native-tools: native-desktop $(NATIVE_DIR)/desktop-tools-check
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-tools.sh

native-host: $(NATIVE_DIR)/flatpak-compat-host $(NATIVE_DIR)/flatpak-compat-launch

$(NATIVE_DIR)/flatpak-compat-gpu-probe: src/native-gpu-probe.cc | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(DL_LIBS)

LAUNCH_HEADERS = src/native-gpu-stage.hh src/native-audio.hh src/native-process.hh src/native-session.hh src/native-install.hh
$(NATIVE_DIR)/flatpak-compat-launch: src/native-launch.cc $(LAUNCH_HEADERS) | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -pthread -o "$@" "$<"

$(NATIVE_DIR)/flatpak-compat-host: src/native-host.cc src/native-media.hh src/native-usb-host.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(ARCHIVE_LIBS)
native: $(addprefix $(NATIVE_DIR)/,bwrap-shim flatpak-compat-broker guest-exec chroot-host glycin-compat.so qt-tmpfile-compat.so)
native-desktop: $(NATIVE_DIR)/flatpak-compat-portal $(NATIVE_DIR)/flatpak-compat-desktop $(NATIVE_DIR)/flatpak-compat-spawn

$(NATIVE_DIR)/flatpak-compat-spawn: src/native-spawn.cc src/native-desktop.hh src/native-documents.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS)

.PHONY: check-native-runtime check-native-extra
check-native-runtime: $(NATIVE_DIR)/flatpak-compat-portal $(NATIVE_DIR)/guest-exec $(NATIVE_DIR)/native-runtime-check $(NATIVE_DIR)/native-runtime-bwrap
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-runtime-check.sh

check-native-extra: $(NATIVE_DIR)/flatpak-compat-portal $(NATIVE_DIR)/native-extra-check
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-extra-check.sh

EIS_CFLAGS ?= $(shell pkg-config --cflags libei-1.0 libeis-1.0)
EIS_LIBS ?= $(shell pkg-config --libs libei-1.0 libeis-1.0)
$(NATIVE_DIR)/native-eis-check: tests/native-extra-check.cc tests/native-eis-check.hh src/native-desktop.hh src/native-documents.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) $(EIS_CFLAGS) -DFPC_EIS_FIXTURE -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS) $(EIS_LIBS)

.PHONY: check-native-usb check-native-host-portals check-native-gpu
check-native-usb: $(NATIVE_DIR)/flatpak-compat-portal $(NATIVE_DIR)/flatpak-compat-host $(NATIVE_DIR)/native-usb-check
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-usb-check.sh
$(NATIVE_DIR)/native-usb-check: src/native-usb-host.hh

check-native-host-portals: $(NATIVE_DIR)/flatpak-compat-portal $(NATIVE_DIR)/native-host-portals-check $(NATIVE_DIR)/native-host-portals-identity
	$(NATIVE_DIR)/native-host-portals-identity
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-host-portals-check.sh --stalled
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-host-portals-check.sh

$(NATIVE_DIR)/native-host-portals-identity: tests/native-host-portals-identity.cc src/native-broker.cc src/native-gpu-stage.hh src/native-rootfs.cc src/native-chroot.cc src/native-wire.cc src/native-rootfs.hh src/native-chroot.hh src/native-wire.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -pthread -o "$@" "$<" src/native-rootfs.cc src/native-chroot.cc src/native-wire.cc $(JSON_C_LIBS) -lutil

check-native-gpu: $(NATIVE_DIR)/native-gpu-check $(NATIVE_DIR)/flatpak-compat-gpu-probe
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-gpu-check.sh
$(NATIVE_DIR)/native-gpu-check: tests/native-gpu-check.cc src/native-rootfs.cc src/native-wire.cc src/native-wire.hh src/native-rootfs.hh src/native-gpu-stage.hh src/native-policy.hh src/native-desktop.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -pthread -o "$@" $(filter %.cc,$^) $(PORTAL_LIBS) $(JSON_C_LIBS)

$(NATIVE_DIR)/native-runtime-bwrap: tests/native-runtime-bwrap.cc src/native-gpu-stage.hh src/bwrap-shim.cc src/native-broker.cc src/native-rootfs.cc src/native-chroot.cc src/native-wire.cc src/native-rootfs.hh src/native-chroot.hh src/native-wire.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -pthread -o "$@" "$<" src/native-rootfs.cc src/native-chroot.cc src/native-wire.cc $(JSON_C_LIBS) -lutil

$(NATIVE_DIR)/native-runtime-check: src/native-spawn.cc
$(NATIVE_DIR)/native-%-check: tests/native-%-check.cc src/native-desktop.hh src/native-documents.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS)

.PHONY: check-native-policy
check-native-policy: $(NATIVE_DIR)/native-policy-check
	"$<"

$(NATIVE_DIR)/native-policy-check: tests/native-policy-check.cc src/native-policy.hh src/native-desktop.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS)

.PHONY: check-native-desktop
check-native-desktop: native-desktop $(NATIVE_DIR)/desktop-file-check
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-desktop.sh

.PHONY: check-native-session
check-native-session: native-desktop $(NATIVE_DIR)/desktop-session-check
	NATIVE_DIR="$(abspath $(NATIVE_DIR))" bash tests/native-session.sh

$(NATIVE_DIR)/desktop-%-check: tests/desktop-%-check.cc src/native-desktop.hh src/native-documents.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS)

$(NATIVE_DIR):
	mkdir -p "$@"

$(NATIVE_DIR)/bwrap-shim: src/bwrap-shim.cc src/native-wire.cc src/native-wire.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" $(filter %.cc,$^) $(JSON_C_LIBS)

$(NATIVE_DIR)/flatpak-compat-broker: src/native-broker.cc src/native-gpu-stage.hh src/native-rootfs.cc src/native-chroot.cc src/native-wire.cc src/native-rootfs.hh src/native-chroot.hh src/native-wire.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -pthread -o "$@" $(filter %.cc,$^) $(JSON_C_LIBS) -lutil

$(NATIVE_DIR)/flatpak-compat-portal: src/native-portal.cc src/native-media.hh src/native-desktop.hh src/native-documents.hh src/native-notifications.hh src/native-portal-tools.inc src/native-portal-media.inc src/native-portal-extra.inc src/native-document-portal.inc src/native-portal-host.inc src/native-portal-usb.inc src/native-usb-host.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS) $(DL_LIBS)

$(NATIVE_DIR)/flatpak-compat-desktop: src/native-desktop.cc src/native-desktop.hh src/native-documents.hh src/native-policy.hh src/native-gpu.hh | $(NATIVE_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(PORTAL_CFLAGS) $(XML_CFLAGS) -std=c++17 -O2 $(WARNINGS) $(LDFLAGS) -o "$@" "$<" $(PORTAL_LIBS) $(JSON_C_LIBS) $(XML_LIBS)

$(NATIVE_DIR)/guest-exec: src/guest-exec.c | $(NATIVE_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 $(WARNINGS) $(LDFLAGS) -static -o "$@" "$<"

$(NATIVE_DIR)/chroot-host: src/chroot-host.c | $(NATIVE_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 $(WARNINGS) $(LDFLAGS) -static -o "$@" "$<"

$(NATIVE_DIR)/glycin-compat.so: src/glycin-compat.c | $(NATIVE_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 $(WARNINGS) $(LDFLAGS) -fPIC -shared -o "$@" "$<" -ldl

$(NATIVE_DIR)/qt-tmpfile-compat.so: src/qt-tmpfile-compat.c | $(NATIVE_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -O2 $(WARNINGS) $(LDFLAGS) -fPIC -shared -o "$@" "$<"
