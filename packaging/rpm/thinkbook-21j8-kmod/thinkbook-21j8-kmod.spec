%{!?buildforkernels:%global buildforkernels akmod}
%global debug_package %{nil}
%global AkmodsBuildRequires patch, make

Name:           thinkbook-21j8-kmod
Version:        0.1.0
Release:        2%{?dist}
Summary:        Kernel modules for Lenovo ThinkBook 21J8 thermal, policy, and power control

License:        GPL-2.0-only
URL:            https://github.com/EL-File4138/acpi-thinkbook-21j8
Source0:        thinkbook-21j8-%{version}.tar.gz

BuildRequires:  kmodtool
BuildRequires:  make
BuildRequires:  patch

%{expand: %(kmodtool --target %{_target_cpu} \
                     --kmodname %{name} \
                     %{?buildforkernels:--%{buildforkernels}} \
                     %{?kernels:--for-kernels "%{?kernels}"} 2> /dev/null \
)}

%description
Out-of-tree kernel modules (thinkbook_21j8.ko and bridged ideapad-laptop.ko)
for the Lenovo ThinkBook 21J8 (LNVNB161216, BIOS LRCN52WW, EC 1.46).

%global _kernel_version ${kernel_version%%___*}
%global _kernel_srcdir ${kernel_version##*___}
%global _kmod_builddir _kmod_build_%{_kernel_version}
%global _kmod_instdir %{buildroot}%{kmodinstdir_prefix}%{_kernel_version}%{kmodinstdir_postfix}

%prep
%setup -q -c -T -a 0
%{?kmodtool_check}

for kernel_version in %{?kernel_versions}; do
    cp -a thinkbook-21j8-%{version} %{_kmod_builddir}
done

%build
for kernel_version in %{?kernel_versions}; do
    pushd %{_kmod_builddir}
    %make_build \
        KDIR=%{_kernel_srcdir} \
        IDEAPAD_SOURCE="$(pwd)/packaging/ideapad-upstream" \
        ALLOW_SOURCE_MISMATCH=1
    popd
done

%install
for kernel_version in %{?kernel_versions}; do
    install -Dpm 0755 %{_kmod_builddir}/integration/ideapad/ideapad-laptop.ko \
        %{_kmod_instdir}/ideapad-laptop.ko
    install -Dpm 0755 %{_kmod_builddir}/thinkbook_21j8.ko \
        %{_kmod_instdir}/thinkbook_21j8.ko
done
%{?akmod_install}

%changelog
* Sat Nov 28 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-2
- Allow root runtime toggling of fan_control_enabled with automatic fan reset on disable

* Fri Nov 27 2026 ThinkBook 21J8 Maintainers <noreply@localhost> - 0.1.0-1
- Initial akmod package for thinkbook_21j8 and bridged ideapad-laptop modules
