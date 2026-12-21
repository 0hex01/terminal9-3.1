CXX      ?= g++
PKGS      = gtk+-3.0 vte-2.91 gnutls gmodule-2.0
CXXFLAGS += -O2 -Wall $(shell pkg-config --cflags $(PKGS))
LDLIBS   += $(shell pkg-config --libs $(PKGS))

PREFIX   ?= /usr/local
BLSH_ARCHIVE = shell/ble-0.4.0-devel3-2.tar.xz
BLSH_PATCH = shell/blesh-terminal9.patch

terminal9: terminal9.cpp history_crypto.hpp history_store.hpp plugins/terminal9-native-plugin.h | shell/blesh/ble.sh
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

native-example-plugin: plugins/native-example.so

plugins/native-example.so: plugins/native-example.cpp plugins/terminal9-native-plugin.h
	$(CXX) $(CXXFLAGS) -fPIC -shared -o $@ $< $(LDLIBS)

shell/blesh/ble.sh: $(BLSH_ARCHIVE) $(BLSH_PATCH)
	mkdir -p shell/blesh
	tar -xJf $< --strip-components=1 -C shell/blesh
	patch --batch --forward --fuzz=0 --no-backup-if-mismatch --directory=shell/blesh -p1 < $(BLSH_PATCH)
	touch $@

install: terminal9
	for name in 9private 9clear 9sandbox 9vm 9vm-gui 9vmopen 9vmdelete 9vmpause 9pause vmpause 9vm-pause 9netns 9sandbox-net 9save 9open 9delete; do install -Dm755 network/pane-command "$(DESTDIR)$(PREFIX)/bin/$$name"; done
	install -Dm755 shell/9ram "$(DESTDIR)$(PREFIX)/bin/9ram"
	install -Dm755 shell/9paste "$(DESTDIR)$(PREFIX)/bin/9paste"
	install -Dm755 shell/9gui "$(DESTDIR)$(PREFIX)/bin/9gui"
	install -Dm755 shell/9history "$(DESTDIR)$(PREFIX)/bin/9history"
	install -Dm755 shell/9help "$(DESTDIR)$(PREFIX)/bin/9help"
	install -Dm755 shell/9signed-on "$(DESTDIR)$(PREFIX)/bin/9signed-on"
	install -Dm755 shell/9signed-off "$(DESTDIR)$(PREFIX)/bin/9signed-off"
	install -Dm755 shell/9signed-status "$(DESTDIR)$(PREFIX)/bin/9signed-status"
	install -Dm755 terminal9 "$(DESTDIR)$(PREFIX)/bin/terminal9"
	install -Dm644 shell/terminal9.desktop "$(DESTDIR)$(PREFIX)/share/applications/terminal9.desktop"
	install -Dm644 shell/terminal9.bashrc "$(DESTDIR)$(PREFIX)/share/terminal9/terminal9.bashrc"
	install -Dm644 shell/terminal9-plugins.bash "$(DESTDIR)$(PREFIX)/share/terminal9/terminal9-plugins.bash"
	install -Dm644 shell/history.bash "$(DESTDIR)$(PREFIX)/share/terminal9/history.bash"
	install -Dm644 shell/terminal9-plugin-shell.bash "$(DESTDIR)$(PREFIX)/share/terminal9/terminal9-plugin-shell.bash"
	install -Dm644 shell/terminal9_shell_logo.png "$(DESTDIR)$(PREFIX)/share/terminal9/terminal9_shell_logo.png"
	install -d "$(DESTDIR)$(PREFIX)/share/terminal9/plugins"
	rm -f "$(DESTDIR)$(PREFIX)/share/terminal9/plugins/clientweb-terminal9.bash"
	install -m644 plugins/example.bash plugins/README.md "$(DESTDIR)$(PREFIX)/share/terminal9/plugins/"
	install -Dm644 plugins/terminal9-native-plugin.h "$(DESTDIR)$(PREFIX)/include/terminal9/terminal9-native-plugin.h"
	install -Dm755 network/history-helper "$(DESTDIR)/usr/libexec/terminal9-network/history-helper"
	install -Dm755 network/ram-session.py "$(DESTDIR)/usr/libexec/terminal9-network/ram-session"
	install -Dm755 network/ram-root.py "$(DESTDIR)/usr/libexec/terminal9-network/ram-root"
	install -Dm755 network/vm-session.py "$(DESTDIR)/usr/libexec/terminal9-network/vm-session"
	install -Dm755 network/vm-key-helper.py "$(DESTDIR)/usr/libexec/terminal9-network/vm-key-helper"
	install -Dm755 network/vm-state-crypt.py "$(DESTDIR)/usr/libexec/terminal9-network/vm-state-crypt"
	install -Dm755 network/session-auth.py "$(DESTDIR)/usr/libexec/terminal9-network/session-auth"
	install -Dm755 network/askpass.py "$(DESTDIR)/usr/libexec/terminal9-network/askpass"
	cd "$(DESTDIR)/usr/libexec/terminal9-network" && /usr/bin/sha256sum history-helper > manifest.sha256 && chmod 0644 manifest.sha256
	cp -R shell/blesh "$(DESTDIR)$(PREFIX)/share/terminal9/"
	mkdir -p examples/sandbox/share examples/sandbox/opt examples/sandbox/srv examples/sandbox/usr-local
	install -d "$(DESTDIR)$(PREFIX)/share/terminal9/sandboxes"
	rm -rf "$(DESTDIR)$(PREFIX)/share/terminal9/sandboxes/example"
	cp -R examples/sandbox "$(DESTDIR)$(PREFIX)/share/terminal9/sandboxes/example"

# Kodachi may have only the copies supplied by an installed Terminal9 package.
VENDOR_DIR ?= /usr/libexec/terminal9/vendor
STAGED_VENDOR = $(CURDIR)/pkg/usr/libexec/terminal9/vendor
PASTA_BIN = $(or $(wildcard /usr/bin/pasta),$(VENDOR_DIR)/bin/pasta)
ISO_BIN = $(or $(wildcard /usr/bin/genisoimage),$(VENDOR_DIR)/bin/genisoimage.real)
PY_EXT = $(shell /usr/bin/python3 -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')
NFQUEUE = $(if $(wildcard /usr/lib/python3/dist-packages/netfilterqueue/_impl$(PY_EXT)),/usr/lib/python3/dist-packages/netfilterqueue,$(VENDOR_DIR)/python/netfilterqueue)

package: network/enter
	$(MAKE) install DESTDIR="$(CURDIR)/pkg" PREFIX=/usr
	install -Dm755 network/terminal9-networkctl "$(CURDIR)/pkg/usr/local/bin/terminal9-networkctl"
	install -Dm755 network/pane-command "$(CURDIR)/pkg/usr/libexec/terminal9-network/pane-command"
	install -Dm755 network/9install "$(CURDIR)/pkg/usr/libexec/terminal9-network/9install"
	install -Dm755 network/9apt "$(CURDIR)/pkg/usr/libexec/terminal9-network/9apt"
	install -Dm755 network/terminal9-block "$(CURDIR)/pkg/usr/libexec/terminal9-network/terminal9-block"
	for name in broker launch approve askpass; do install -Dm755 network/$$name.py "$(CURDIR)/pkg/usr/libexec/terminal9-network/$$name"; done
	install -Dm644 network/policy.py "$(CURDIR)/pkg/usr/libexec/terminal9-network/policy.py"
	install -Dm755 network/enter "$(CURDIR)/pkg/usr/libexec/terminal9-network/enter"
	# Vendored fallbacks for hosts without the distro packages (e.g. Kodachi
	# has no Debian repo): pasta, genisoimage+libmagic, python3-netfilterqueue.
	install -d "$(CURDIR)/pkg/usr/libexec/terminal9/vendor/bin" \
		"$(CURDIR)/pkg/usr/libexec/terminal9/vendor/lib" \
		"$(CURDIR)/pkg/usr/libexec/terminal9/vendor/python/netfilterqueue"
	install -m755 "$(PASTA_BIN)" "$(STAGED_VENDOR)/bin/pasta"
	install -m755 "$(ISO_BIN)" "$(STAGED_VENDOR)/bin/genisoimage.real"
	install -m755 network/genisoimage-vendor "$(CURDIR)/pkg/usr/libexec/terminal9/vendor/bin/genisoimage"
	set -e; for lib in libmagic.so.1 libnetfilter_queue.so.1 libnfnetlink.so.0 libmnl.so.0; do \
		src=/usr/lib/x86_64-linux-gnu/$$lib; \
		if [ ! -f "$$src" ]; then src="$(VENDOR_DIR)/lib/$$lib"; fi; \
		install -m644 "$$src" "$(STAGED_VENDOR)/lib/$$lib"; \
	done
	install -m644 "$(NFQUEUE)/__init__.py" "$(NFQUEUE)/_version.py" \
		"$(NFQUEUE)/_impl$(PY_EXT)" "$(STAGED_VENDOR)/python/netfilterqueue/"
	install -d "$(CURDIR)/pkg/etc/systemd/system"
	install -m644 network/terminal9-network.socket network/terminal9-network@.service "$(CURDIR)/pkg/etc/systemd/system/"
	install -Dm644 "$(CURDIR)/pkg/DEBIAN/postinst" "$(CURDIR)/pkg/usr/share/terminal9/guest-postinst"
	rm -f "$(CURDIR)/pkg/usr/share/terminal9/guest-payload.tar.gz"
	tar -C "$(CURDIR)/pkg" --owner=0 --group=0 -czf "$(CURDIR)/guest-payload.tar.gz" usr etc
	install -Dm644 "$(CURDIR)/guest-payload.tar.gz" "$(CURDIR)/pkg/usr/share/terminal9/guest-payload.tar.gz"
	rm -f "$(CURDIR)/guest-payload.tar.gz"
	dpkg-deb --root-owner-group --build pkg .

tests/selection: tests/selection.cpp terminal9.cpp history_crypto.hpp history_store.hpp plugins/terminal9-native-plugin.h
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

tests/native-plugin-abi: tests/native_plugin_abi.cpp plugins/terminal9-native-plugin.h
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

test: tests/selection terminal9 tests/native-plugin-abi native-example-plugin
	./tests/selection
	./tests/native-plugin-abi ./plugins/native-example.so
	/usr/bin/python3 tests/plugins.py
	/usr/bin/python3 tests/history.py
	/usr/bin/python3 tests/ram_session.py
	/usr/bin/python3 tests/network_broker_trust.py
	/usr/bin/python3 tests/vm_session.py
	/usr/bin/python3 tests/session_auth.py

clean:
	rm -f terminal9
	rm -f tests/selection
	rm -f tests/native-plugin-abi
	rm -f plugins/native-example.so
	rm -rf shell/blesh

.DELETE_ON_ERROR:
.PHONY: install package test clean install-network

network/enter: network/enter.c
	$(CC) -O2 -Wall -Wextra -o $@ $<

# Explicit administrator operation only. Grant capabilities to the installed
# root-owned copy, not the build tree. Activation is a separate admin step.
install-network: network/enter
	install -Dm755 -o root -g root network/terminal9-networkctl /usr/local/bin/terminal9-networkctl
	install -d -o root -g root -m755 /usr/libexec/terminal9-network
	install -m755 -o root -g root network/history-helper network/pane-command network/9install network/9apt network/terminal9-block /usr/libexec/terminal9-network/
	install -m755 -o root -g root network/ram-session.py /usr/libexec/terminal9-network/ram-session
	install -m755 -o root -g root network/ram-root.py /usr/libexec/terminal9-network/ram-root
	install -m755 -o root -g root network/vm-session.py /usr/libexec/terminal9-network/vm-session
	install -m755 -o root -g root network/vm-key-helper.py /usr/libexec/terminal9-network/vm-key-helper
	install -m755 -o root -g root network/vm-state-crypt.py /usr/libexec/terminal9-network/vm-state-crypt
	install -m755 -o root -g root network/session-auth.py /usr/libexec/terminal9-network/session-auth
	for name in broker launch approve askpass; do install -o root -g root -m755 network/$$name.py /usr/libexec/terminal9-network/$$name; done
	install -o root -g root -m644 network/policy.py /usr/libexec/terminal9-network/
	cd /usr/libexec/terminal9-network && /usr/bin/sha256sum history-helper > manifest.sha256 && chmod 0644 manifest.sha256
	install -o root -g root -m755 network/enter /usr/libexec/terminal9-network/enter
	/usr/sbin/setcap cap_sys_admin,cap_setpcap=ep /usr/libexec/terminal9-network/enter
	install -o root -g root -m644 network/terminal9-network.socket network/terminal9-network@.service /etc/systemd/system/
