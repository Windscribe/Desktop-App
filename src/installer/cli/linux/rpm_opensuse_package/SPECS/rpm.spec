# make sure rpmbuild does not attempt to strip our binaries, which sometimes causes corruption
%define debug_package %{nil}
%define __strip /bin/true

%global __provides_exclude_from .*
%global __requires_exclude_from .*


Name:		windscribe-cli
Version:	2.6.0
Release:	0
Summary:	Windscribe CLI Client

Group:		Applications/Internet
License:	GPLv2
URL:		https://www.windscribe.com
Vendor:		Windscribe Limited
BuildArch:	x86_64
Source0:	windscribe.tar
Conflicts:	windscribe

Requires:	bash
Requires:	nftables
Requires:	glibc >= 2.35
Requires:	libstdc++6
Requires:	glib2
Requires:	zlib
Requires:	libbrotlidec1
Requires:	libdbus-1-3
Requires:	libsystemd0
Requires:	sudo
Requires:	shadow
Requires:	procps
Requires:	polkit
Requires:	pkexec
Requires:	iproute2
Requires:	iw
Requires:	ethtool
Requires:	psmisc
Requires:	coreutils
Requires:	libgthread-2_0-0
Requires:	libacl1

%description
Windscribe CLI client.

%prep

%build

%install
rm -rf %{buildroot}
mkdir -p %{buildroot}
mv -f %{_builddir}/* %{buildroot}

%posttrans
killall -q Windscribe || true
systemctl daemon-reload || true
systemctl preset windscribe-helper || true
systemctl restart windscribe-helper || true

%post
# Ensure the windscribe service group and user exist
getent group windscribe >/dev/null 2>&1 || groupadd windscribe
id -u windscribe >/dev/null 2>&1 || useradd -r -g windscribe -s /bin/false windscribe
ln -sf /opt/windscribe/windscribe-cli /usr/bin/windscribe-cli
chgrp windscribe /opt/windscribe/Windscribe && chmod 2755 /opt/windscribe/Windscribe
mkdir -p /etc/windscribe
# Apply usr/lib/NetworkManager/conf.d/90-windscribe.conf (tunnel interfaces unmanaged) without restarting NetworkManager.
if systemctl is-active --quiet NetworkManager; then nmcli general reload conf >/dev/null 2>&1 || true; fi
echo linux_rpm_opensuse_x64_cli > /etc/windscribe/platform

%preun
if [ $1 -eq 0 ]; then
    timeout 10 killall -q -w Windscribe || killall -q -KILL Windscribe || true
    systemctl stop windscribe-helper || true
    systemctl disable windscribe-helper || true
    nft delete table inet windscribe 2>/dev/null || true
    ip link del utun420 2>/dev/null || true
fi

%postun
if [ $1 -eq 0 ]; then
    userdel -f windscribe || true
    groupdel -f windscribe || true
    rm -f /usr/bin/windscribe-cli
    rm -rf /var/log/windscribe
    rm -rf /var/lib/windscribe
    rm -rf /etc/windscribe
    rm -rf /opt/windscribe
else
    rm -rf /etc/windscribe/stunnel.conf /etc/windscribe/config.ovpn /etc/windscribe/windscribe_servers
fi

%files
%defattr(-,root,root,-)
/opt/windscribe/*
/usr/lib/systemd/system-preset/69-windscribe-helper.preset
%dir /usr/lib/NetworkManager
%dir /usr/lib/NetworkManager/conf.d
/usr/lib/NetworkManager/conf.d/90-windscribe.conf
/usr/lib/systemd/system/windscribe-helper.service
/usr/lib/systemd/user/windscribe.service
