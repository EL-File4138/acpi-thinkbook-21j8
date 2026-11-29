Name:           thinkbook-21j8-gui
Version:        0.1.0
Release:        3%{?dist}
Summary:        GTK4/libadwaita desktop GUI for the ThinkBook 21J8 hardware controller

License:        GPL-2.0-only
URL:            https://github.com/EL-File4138/acpi-thinkbook-21j8
Source0:        %{name}-%{version}.tar.gz
Source1:        %{name}-%{version}-vendor.tar.xz

ExclusiveArch:  x86_64
BuildRequires:  cargo
BuildRequires:  desktop-file-utils
BuildRequires:  gcc
BuildRequires:  gettext
BuildRequires:  pkgconfig(gtk4) >= 4.14
BuildRequires:  pkgconfig(libadwaita-1) >= 1.5
BuildRequires:  rust

Requires:       hicolor-icon-theme
Requires:       thinkbook-21j8 >= %{version}-4

%description
Native Rust GTK4/libadwaita desktop application (thinkbook-21j8-gui) for the
Lenovo ThinkBook 21J8 (LNVNB161216, BIOS LRCN52WW, EC 1.46) hardware controller.

Communicates unprivileged with thinkbook-21j8d over system D-Bus with Polkit
authorization for live thermal telemetry, fan manual/timed/curve control,
platform profile and DYTC/SUBE policy overlays, CPU CPL1/CPL2 power limits,
system boot/resume configuration, and per-user presets.

%prep
%autosetup -n %{name}-%{version} -a 1

%build
export CARGO_HOME="$PWD/.cargo-home"
cargo build --release --offline --locked

%install
install -Dpm 0755 target/release/thinkbook-21j8-gui \
    %{buildroot}%{_bindir}/thinkbook-21j8-gui
install -Dpm 0644 data/io.github.el_file4138.ThinkBook21J8.desktop \
    %{buildroot}%{_datadir}/applications/io.github.el_file4138.ThinkBook21J8.desktop
install -Dpm 0644 data/io.github.el_file4138.ThinkBook21J8.svg \
    %{buildroot}%{_datadir}/icons/hicolor/scalable/apps/io.github.el_file4138.ThinkBook21J8.svg
for lang in $(cat po/LINGUAS); do
    install -d %{buildroot}%{_datadir}/locale/${lang}/LC_MESSAGES
    msgfmt -c -o %{buildroot}%{_datadir}/locale/${lang}/LC_MESSAGES/%{name}.mo \
        po/${lang}.po
done
%find_lang %{name}

%check
desktop-file-validate \
    %{buildroot}%{_datadir}/applications/io.github.el_file4138.ThinkBook21J8.desktop
export CARGO_HOME="$PWD/.cargo-home"
cargo test --release --offline --locked

%files -f %{name}.lang
%license LICENSE
%{_bindir}/thinkbook-21j8-gui
%{_datadir}/applications/io.github.el_file4138.ThinkBook21J8.desktop
%{_datadir}/icons/hicolor/scalable/apps/io.github.el_file4138.ThinkBook21J8.svg

%changelog
* Sun Nov 29 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-3
- Fix Overview performance profile slider release commit and Quiet + VAIM switching

* Sat Nov 28 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-2
- Add header bar toggle button and read-only banner action for enable_control

* Sat Nov 28 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-1
- Initial Fedora package for ThinkBook 21J8 GTK4/libadwaita GUI
