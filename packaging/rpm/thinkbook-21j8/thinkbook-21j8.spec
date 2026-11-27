Name:           thinkbook-21j8
Version:        0.1.0
Release:        1%{?dist}
Summary:        Userspace configuration and systemd integration for ThinkBook 21J8 controller

License:        GPL-2.0-only
URL:            https://github.com/EL-File4138/acpi-thinkbook-21j8
Source0:        %{name}-%{version}.tar.gz

BuildArch:      noarch
BuildRequires:  python3
BuildRequires:  systemd-rpm-macros

Requires:       python3
Requires:       systemd
Provides:       thinkbook-21j8-kmod-common = %{version}-%{release}

%description
Userspace configuration, opt-in boot/resume restoration service, depmod
override, and ABI documentation for the Lenovo ThinkBook 21J8 (LNVNB161216,
BIOS LRCN52WW, EC 1.46) integrated thermal, platform-profile, and power-limit
kernel controller.

The restoration service is installed disabled by default and only acts when
explicitly enabled and configured under /etc/thinkbook-21j8/controller.json.

%prep
%autosetup -n %{name}-%{version}

%build
# Pure Python userspace helpers and static configuration files.

%install
install -Dpm 0644 tools/controller_config.py \
    %{buildroot}%{_libexecdir}/thinkbook-21j8/controller_config.py
install -Dpm 0644 tools/controller_restore.py \
    %{buildroot}%{_libexecdir}/thinkbook-21j8/controller_restore.py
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
python3 -B -m unittest discover -s tools -p 'test_controller_*.py' -v

%post
%systemd_post thinkbook-21j8-restore.service

%preun
%systemd_preun thinkbook-21j8-restore.service

%postun
%systemd_postun thinkbook-21j8-restore.service

%files
%doc README.md
%doc docs/CONTROLLER_CONFIGURATION.md
%doc docs/FAN_CONTROL_ABI.md
%doc docs/HARDWARE_FACTS.md
%doc docs/INVESTIGATION.md
%doc docs/POLICY_CONTROL_ABI.md
%doc docs/POWER_CONTROL_ABI.md
%dir %{_libexecdir}/thinkbook-21j8
%{_libexecdir}/thinkbook-21j8/controller_config.py
%{_libexecdir}/thinkbook-21j8/controller_restore.py
%{_unitdir}/thinkbook-21j8-restore.service
%{_prefix}/lib/systemd/system-sleep/thinkbook-21j8-sleep
%{_prefix}/lib/depmod.d/thinkbook-21j8.conf
%dir %attr(0750,root,root) %{_sysconfdir}/thinkbook-21j8

%changelog
* Fri Nov 27 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-1
- Initial Fedora package for ThinkBook 21J8 userspace helpers and depmod override
