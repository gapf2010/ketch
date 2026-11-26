Name:           ketch
Version:        0.1.1
Release:        1%{?dist}
Summary:        Lightweight graphical FTP and SFTP client

License:        MIT
URL:            https://github.com/gapf2010/ketch
Source0:        %{url}/archive/v%{version}/%{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  pkgconfig(gtk+-3.0)
BuildRequires:  pkgconfig(libssh2)
BuildRequires:  desktop-file-utils

%description
Ketch is a small FTP and SFTP client written in C with GTK 3. It shows local
and remote files side by side, transfers files and whole folders by drag and
drop, and keeps a queue of pending uploads and downloads.

SFTP logins use the same keys as the ssh command, including ssh-agent and
~/.ssh/config. Saved connections remember each host's settings, but passwords
and passphrases are never stored.

%prep
%autosetup

%build
%set_build_flags
%make_build

%install
%make_install PREFIX=%{_prefix}

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/%{name}.desktop

%files
%license LICENSE
%doc README.md
%{_bindir}/%{name}
%{_datadir}/applications/%{name}.desktop
%{_datadir}/icons/hicolor/*/apps/%{name}.png
%{_datadir}/icons/hicolor/scalable/apps/%{name}.svg

%changelog
* Thu Nov 26 2026 gapf2010 <gapf2010@gmail.com> - 0.1.1-1
- Initial package
