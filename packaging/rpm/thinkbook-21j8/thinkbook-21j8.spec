Name:           thinkbook-21j8
Version:        0.1.0
Release:        4%{?dist}
Summary:        Userspace D-Bus daemon, CLI, and systemd integration for ThinkBook 21J8 controller

License:        GPL-2.0-only
URL:            https://github.com/EL-File4138/acpi-thinkbook-21j8
Source0:        %{name}-%{version}.tar.gz

ExclusiveArch:  x86_64
BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  pkgconfig(libsystemd)
BuildRequires:  systemd-rpm-macros

Requires:       polkit
Requires:       systemd
Provides:       thinkbook-21j8-kmod-common = %{version}-%{release}

%description
C userspace D-Bus daemon (thinkbook-21j8d), CLI (thinkbookctl), Polkit policy,
opt-in boot/resume restoration service, depmod override, and ABI documentation
for the Lenovo ThinkBook 21J8 (LNVNB161216, BIOS LRCN52WW, EC 1.46) integrated
thermal, platform-profile, and power-limit kernel controller.

The restoration service is installed disabled by default and only acts when
explicitly enabled and configured under /etc/thinkbook-21j8/controller.json.
The D-Bus daemon is bus-activated on demand via
io.github.el_file4138.ThinkBook21J8.

%prep
%autosetup -n %{name}-%{version}

%build
%set_build_flags
%make_build daemon

%install
install -Dpm 0755 daemon/thinkbook-21j8d \
    %{buildroot}%{_libexecdir}/thinkbook-21j8/thinkbook-21j8d
install -Dpm 0755 daemon/thinkbookctl \
    %{buildroot}%{_bindir}/thinkbookctl

install -Dpm 0644 integration/dbus/io.github.el_file4138.ThinkBook21J8.conf \
    %{buildroot}%{_datadir}/dbus-1/system.d/io.github.el_file4138.ThinkBook21J8.conf
install -Dpm 0644 integration/dbus/io.github.el_file4138.ThinkBook21J8.service \
    %{buildroot}%{_datadir}/dbus-1/system-services/io.github.el_file4138.ThinkBook21J8.service
install -Dpm 0644 integration/dbus/io.github.el_file4138.ThinkBook21J8.policy \
    %{buildroot}%{_datadir}/polkit-1/actions/io.github.el_file4138.ThinkBook21J8.policy

install -Dpm 0644 integration/systemd/thinkbook-21j8-dbus.service \
    %{buildroot}%{_unitdir}/thinkbook-21j8-dbus.service
install -Dpm 0644 integration/systemd/thinkbook-21j8-restore.service \
    %{buildroot}%{_unitdir}/thinkbook-21j8-restore.service
install -Dpm 0755 integration/systemd/thinkbook-21j8-sleep \
    %{buildroot}%{_prefix}/lib/systemd/system-sleep/thinkbook-21j8-sleep

install -d -m 0755 %{buildroot}%{_prefix}/lib/depmod.d
printf 'override ideapad-laptop * extra/thinkbook-21j8\n' \
    > %{buildroot}%{_prefix}/lib/depmod.d/thinkbook-21j8.conf
chmod 0644 %{buildroot}%{_prefix}/lib/depmod.d/thinkbook-21j8.conf

install -d -m 0750 %{buildroot}%{_sysconfdir}/thinkbook-21j8

%check
%set_build_flags
cc -std=c11 -O2 -Wall -Wextra -Werror $CFLAGS $(pkg-config --cflags libsystemd) \
    daemon/controller_core.c daemon/controller_core_test.c \
    -o daemon/.controller-core-test $LDFLAGS $(pkg-config --libs libsystemd)
./daemon/.controller-core-test

%post
%systemd_post thinkbook-21j8-dbus.service thinkbook-21j8-restore.service

%preun
%systemd_preun thinkbook-21j8-dbus.service thinkbook-21j8-restore.service

%postun
%systemd_postun_with_restart thinkbook-21j8-dbus.service
%systemd_postun thinkbook-21j8-restore.service

%files
%license LICENSE
%doc README.md
%doc docs/CONTROLLER_CONFIGURATION.md
%doc docs/DBUS_CONTROL_ABI.md
%doc docs/FAN_CONTROL_ABI.md
%doc docs/HARDWARE_FACTS.md
%doc docs/INVESTIGATION.md
%doc docs/POLICY_CONTROL_ABI.md
%doc docs/POWER_CONTROL_ABI.md
%{_bindir}/thinkbookctl
%dir %{_libexecdir}/thinkbook-21j8
%{_libexecdir}/thinkbook-21j8/thinkbook-21j8d
%{_datadir}/dbus-1/system.d/io.github.el_file4138.ThinkBook21J8.conf
%{_datadir}/dbus-1/system-services/io.github.el_file4138.ThinkBook21J8.service
%{_datadir}/polkit-1/actions/io.github.el_file4138.ThinkBook21J8.policy
%{_unitdir}/thinkbook-21j8-dbus.service
%{_unitdir}/thinkbook-21j8-restore.service
%{_prefix}/lib/systemd/system-sleep/thinkbook-21j8-sleep
%{_prefix}/lib/depmod.d/thinkbook-21j8.conf
%dir %attr(0750,root,root) %{_sysconfdir}/thinkbook-21j8

%changelog
* Sat Nov 28 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-4
- Add SetControlEnabled D-Bus method, Polkit toggle-control action, and thinkbookctl control on/off

* Sat Nov 28 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-3
- Align policy conflict validation with DSDT and kernel executor rules

* Fri Nov 27 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-2
- Replace Python helpers with pure C sd-bus daemon (thinkbook-21j8d) and CLI (thinkbookctl)
- Add system D-Bus and Polkit integration

* Fri Nov 27 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-1
- Initial Fedora package for ThinkBook 21J8 userspace helpers and depmod override
