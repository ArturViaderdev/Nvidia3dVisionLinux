#!/bin/sh
# 3dvisionlinux installer for Bazzite and other immutable (rpm-ostree / Fedora Atomic) systems.
# Instalador de 3dvisionlinux para Bazzite y otros sistemas inmutables (rpm-ostree / Fedora Atomic).
#
# NOT TESTED on Bazzite. / NO PROBADO en Bazzite.
#
# Differences from install.sh / Diferencias con install.sh:
#  - The host has no compiler (the system is read-only): it uses the binaries included in prebuilt/,
#    or builds them inside a toolbox / distrobox container if you pass --build.
#    El sistema no tiene compilador (es de solo lectura): usa los binarios incluidos en prebuilt/,
#    o los compila dentro de un contenedor toolbox / distrobox si pasas --build.
#  - Installs the udev rule for the emitter in /etc (writable on rpm-ostree), asking for sudo.
#    Instala la regla udev del emisor en /etc (escribible en rpm-ostree), pidiendo sudo.
#  - Installs the layer for Steam installed with the system (Bazzite) and for Steam Flatpak.
#    Instala la capa para el Steam del sistema (Bazzite) y para Steam Flatpak.
#
# Usage / Uso:   ./install-bazzite.sh            (included binaries / binarios incluidos)
#                ./install-bazzite.sh --build    (build in a toolbox first / compilar antes en un toolbox)
set -e
cd "$(dirname "$0")"

if [ "$1" = "--build" ]; then
  # build inside a container: toolbox (Fedora) or distrobox, with gcc-c++ installed there
  if command -v toolbox >/dev/null 2>&1; then
    echo "Building in a toolbox container (fedora-toolbox) / Compilando en un contenedor toolbox..."
    toolbox list --containers 2>/dev/null | grep -q fedora-toolbox || toolbox create -y
    toolbox run sh -c 'command -v g++ >/dev/null || sudo dnf install -y gcc-c++ glibc-devel.i686 libstdc++-devel.i686 || sudo dnf install -y gcc-c++'
    toolbox run ./build.sh
  elif command -v distrobox >/dev/null 2>&1; then
    echo "Building in a distrobox container (3dvision-build) / Compilando en un contenedor distrobox..."
    distrobox list 2>/dev/null | grep -q 3dvision-build || distrobox create -Y -n 3dvision-build -i registry.fedoraproject.org/fedora-toolbox:latest
    distrobox enter 3dvision-build -- sh -c 'command -v g++ >/dev/null || sudo dnf install -y gcc-c++ glibc-devel.i686 libstdc++-devel.i686 || sudo dnf install -y gcc-c++'
    distrobox enter 3dvision-build -- ./build.sh
  else
    echo "No toolbox / distrobox found: using the included binaries / Sin toolbox ni distrobox: uso los binarios incluidos."
  fi
elif command -v g++ >/dev/null 2>&1; then
  ./build.sh || echo "Could not rebuild: using the included binaries / No se pudo recompilar: uso los binarios incluidos."
fi
# binaries: the ones just built (build/, not in git) or else the included ones (prebuilt/)
bin() { if [ -f "build/$1" ]; then echo "build/$1"; elif [ -f "prebuilt/$1" ]; then echo "prebuilt/$1"; fi; }
[ -n "$(bin lib3dvision_layer.so)" ] || { echo "Missing / Falta lib3dvision_layer.so (./install-bazzite.sh --build)"; exit 1; }

install_to() {   # $1 = data dir (has vulkan/implicit_layer.d), $2 = lib dir
  mkdir -p "$1/vulkan/implicit_layer.d" "$2"
  cp "$(bin lib3dvision_layer.so)" "$2/"
  sed "s#@LIB@#$2/lib3dvision_layer.so#" 3dvision_layer.json.in > "$1/vulkan/implicit_layer.d/3dvision.json"
  echo "  layer / capa -> $1/vulkan/implicit_layer.d/3dvision.json"
  if [ -n "$(bin lib3dvision_layer32.so)" ]; then  # 32-bit games / juegos de 32 bits
    cp "$(bin lib3dvision_layer32.so)" "$2/"
    sed "s#@LIB@#$2/lib3dvision_layer32.so#; s#VK_LAYER_3DVISION_linux#VK_LAYER_3DVISION_linux_32#" 3dvision_layer.json.in \
      > "$1/vulkan/implicit_layer.d/3dvision32.json"
    echo "  32-bit layer / capa 32 bits -> $1/vulkan/implicit_layer.d/3dvision32.json"
  fi
}

echo "Installing 3dvisionlinux (Bazzite) / Instalando 3dvisionlinux (Bazzite)..."
# Steam installed with the system (Bazzite's default): the user's Vulkan layer folder
install_to "${XDG_DATA_HOME:-$HOME/.local/share}" "$HOME/.local/lib/3dvision"

FP="$HOME/.var/app/com.valvesoftware.Steam"
if [ -d "$FP" ]; then
  install_to "$FP/data" "$FP/data/3dvision-lib"
  echo "  (Steam Flatpak found / detectado Steam Flatpak)"
fi

mkdir -p "$HOME/.local/bin"
for t in 3dvision-run 3dvision-recorder 3dvision-shader-scan; do
  cp "tools/$t" "$HOME/.local/bin/$t"
  chmod +x "$HOME/.local/bin/$t"
done
[ -n "$(bin 3dvision-tool)" ] && cp "$(bin 3dvision-tool)" "$HOME/.local/bin/3dvision-tool"
echo "  launcher / lanzador -> $HOME/.local/bin/3dvision-run"

# perfiles predeterminados de juegos (profiles/): se renuevan en cada instalación; tu perfil propio
# (~/.config/3dvision/<juego>.conf) manda sobre ellos
install_profiles() {   # $1 = carpeta de configuración
  ls profiles/*.conf >/dev/null 2>&1 || return 0
  mkdir -p "$1/defaults"
  cp profiles/*.conf "$1/defaults/"
}

CFG="${XDG_CONFIG_HOME:-$HOME/.config}/3dvision"
mkdir -p "$CFG"
[ -f "$CFG/default.conf" ] || cp default.conf.example "$CFG/default.conf"
install_profiles "$CFG"
if [ -d "$FP" ]; then
  mkdir -p "$FP/config/3dvision"
  [ -f "$FP/config/3dvision/default.conf" ] || cp default.conf.example "$FP/config/3dvision/default.conf"
  install_profiles "$FP/config/3dvision"
  [ -f "$CFG/nvstusb.fw" ] && cp "$CFG/nvstusb.fw" "$FP/config/3dvision/" || true
fi

# udev rule for the emitter: /etc is writable on rpm-ostree systems
if [ ! -f /etc/udev/rules.d/60-3dvision.rules ]; then
  echo
  echo "Installing the emitter's udev rule (needs sudo) / Instalando la regla udev del emisor (necesita sudo):"
  if sudo install -m 0644 udev/60-3dvision.rules /etc/udev/rules.d/60-3dvision.rules; then
    sudo udevadm control --reload-rules || true
    sudo udevadm trigger --subsystem-match=usb --attr-match=idVendor=0955 || true
    echo "  -> /etc/udev/rules.d/60-3dvision.rules (unplug and replug the emitter / desenchufa y enchufa el emisor)"
  else
    echo "  -> failed / falló: sudo cp udev/60-3dvision.rules /etc/udev/rules.d/"
  fi
fi

echo
echo "Emitter / Emisor:"
"$HOME/.local/bin/3dvision-tool" status || true
[ -f "$CFG/nvstusb.fw" ] || echo "  -> Firmware missing / Falta el firmware: 3dvision-tool extract-fw <nvstusb.sys> (README)"

cat <<EOT

Done / Listo. Steam launch options / Opciones de lanzamiento de Steam:

  NV3D_MODE=replay $HOME/.local/bin/3dvision-run %command%

Bazzite notes (untested) / Notas para Bazzite (sin probar):
 - Use Desktop Mode, not Game Mode (gamescope composites every frame and breaks frame-sequential 3D).
   Usa el Modo Escritorio, no el Modo Juego (gamescope compone cada fotograma y rompe el 3D secuencial).
 - Frame-sequential 3D needs an X11 session with no compositing. On a Wayland session it will most
   likely not work. / El 3D secuencial necesita una sesión X11 sin composición; en Wayland lo más
   probable es que no funcione.
 - Set the monitor to 120 Hz in System Settings > Display (tools/set-120hz.sh needs X11 / xrandr).
   Pon el monitor a 120 Hz en Preferencias del sistema > Pantalla (tools/set-120hz.sh necesita X11).
EOT
