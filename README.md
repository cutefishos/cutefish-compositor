# Cutefish Compositor

The Cutefish Wayland compositor, with window management, the desktop shell,
the lock screen and Xwayland in one process. Its Wayland server and window
management are designed after Chromium's Exo and Ash.

<img src="screenshots/desktop.jpg" alt="Cutefish desktop" width="1080">

## Dependencies

cutefish-toolkit, the cutefish-framework clients and libwayland 1.23 or newer.
At runtime it needs `adwaita-icon-theme` and `xwayland`. Tests also need
`libgtest-dev`.

## Build

```bash
mkdir build
cd build
cmake -DCMAKE_INSTALL_PREFIX:PATH=/usr ..
make
sudo make install
```

Pass `-DBUILD_TESTING=ON` to build the tests.

## Open-source references

Parts of the compositor were written with an open-source project as their
reference:

- `src/input/pointer_acceleration.cpp`: pointer acceleration curves,
  reimplemented from [IOHIDFamily](https://github.com/apple-oss-distributions/IOHIDFamily)
  (Apple Public Source License 2.0): `IOHIDParametricAcceleration`'s
  parametric curve. Its curve table is the `HIDAccelCurves` table of
  IOHIDFamily's generic HID pointer, converted from 16.16 fixed point, so
  the file is under the APSL 2.0; see [LICENSE.apsl](LICENSE.apsl).

## License

BSD-3-Clause; see [LICENSE](LICENSE). Files that follow Chromium's code keep
its notice in [LICENSE.chromium](LICENSE.chromium), code from sommelier
in [LICENSE.sommelier](LICENSE.sommelier), and
`src/input/pointer_acceleration.cpp` is under the APSL 2.0
([LICENSE.apsl](LICENSE.apsl)).

## Crystal Glass y Webtop/Selkies (este fork)

Este fork integra los cambios de `webtop-cutefish-wayland` directamente en el
código, sobre la revisión upstream `489f5f3`. Conserva las mejoras posteriores a
`1c0a077`, incluidas las transiciones de ventanas y el renderer dividido en
`egl_renderer.cpp` y `egl_renderer_draw.cpp`. No hay que aplicar parches externos.

- Salida Wayland anidada con `RemoteDesktop`, EGL surfaceless, entrada, resolución
  dinámica y scroll de Selkies/Pixelflux.
- Crystal Glass nativo y **Crystal Glass Settings**, con el toolkit de Cutefish,
  D-Bus de sesión, perfiles, exclusiones y persistencia.
- Opción **Fondos grises y negros** de la versión anterior a YouTube. Conserva
  colores/detalle y los formatos de vídeo YUV reconocidos; es una aproximación y
  puede afectar imágenes grises lisas ya mezcladas en RGB. No incluye la extensión
  de YouTube, su puente ni la reconstrucción de texto.
- Portapapeles de Selkies autorizado sólo en modo Webtop (`CUTEFISH_WEBTOP=1`),
  para el lanzador Selkies del mismo usuario; la sesión nativa conserva su política.

### Ajustes

Abre **Crystal Glass Settings** desde el lanzador o ejecuta
`cutefish-crystal-glass-settings`. Los cambios se aplican al momento a las ventanas
existentes y futuras. Hay tres interruptores: efectos, material Crystal Glass y
fondos grises/negros. También hay perfiles Crystal/Soft/Prism, restauración y
exclusiones por application ID exacto.

| Control | Valor inicial |
| --- | ---: |
| Transparencia | 25 % |
| Blur | 25 % |
| Esquinas redondeadas | 45 % |
| Anchura del bisel | 55 % |
| Profundidad | 50 % |
| Refracción | 40 % |
| Aberración cromática | 5 % |
| Reflejos | 15 % |
| Iluminación de bordes | 75 % |
| Sombreado interior | 10 % |
| Saturación | 100 % |
| Tinte | 5 % |

Se aplica a ventanas normales de Cutefish, Qt, GTK, Chromium y XWayland. Se excluyen
escritorio, dock, paneles, ventanas emergentes y pantalla completa. El blur nativo
del cliente se conserva por separado; no se utiliza Picom ni un compositor X11.
Cerrar y minimizar la aplicación de ajustes conserva la corrección de la cabecera.

La configuración se guarda atómicamente en
`$XDG_CONFIG_HOME/cutefish/crystal-glass.json`, con fallback en
`~/.config/cutefish/crystal-glass.json`. Un archivo inexistente o inválido utiliza
los valores iniciales. La clave retirada `chromiumIntegration` se ignora al leer
perfiles antiguos, conservando el resto de sus valores.

El compositor publica `org.cutefish.CrystalGlass` en el bus de sesión, objeto
`/org/cutefish/CrystalGlass`: `GetSettings() → s`, `UpdateSettings(s) → b`,
`Reset() → b` y señal `SettingsChanged`. Los porcentajes se validan entre 0 y 100;
una actualización inválida se rechaza completa. Las claves son `transparency`,
`blur`, `rounding`, `bevel`, `depth`, `refraction`, `chroma`, `reflections`,
`edgeLight`, `innerShadow`, `saturation`, `tint`; los booleanos son `enabled`,
`material`, `backgroundOnly`, y los IDs están en `excludedApplications`.

```bash
# Dentro del terminal de la sesión Cutefish:
gdbus call --session --dest org.cutefish.CrystalGlass \
  --object-path /org/cutefish/CrystalGlass \
  --method org.cutefish.CrystalGlass.UpdateSettings \
  '{"transparency":25,"blur":25,"backgroundOnly":true}'
```

### Imagen Webtop y paquetes Debian

`Dockerfile.webtop` construye la imagen por etapas desde
`ghcr.io/linuxserver/baseimage-selkies:debiantrixie`, fijada por digest. Compila
**este árbol local**, genera el DEB y lo instala con APT en la imagen final.
Mantiene s6, Selkies, Pixelflux, audio, aplicaciones proot y Wayland. Las herramientas
y cabeceras de desarrollo permanecen en la etapa builder. PipeWire y SPA se
resuelven con pkg-config; gettext compila las traducciones.

```bash
# Compilar la imagen:
docker build -f Dockerfile.webtop --build-arg BUILD_JOBS=4 \
  -t cutefish-fork-webtop:local .

# Exportar DEB a un directorio vacío:
docker build -f Dockerfile.webtop --target packages \
  --output type=local,dest=dist .
tools/verify-package.sh dist/cutefish-compositor_*.deb

# Sesión independiente con perfil persistente:
docker run -d --name cutefish-fork --shm-size=1g \
  -p 127.0.0.1:3002:3001 -v cutefish-fork-config:/config \
  -e SELKIES_ENABLE_BASIC_AUTH=false -e PASSWORD= \
  cutefish-fork-webtop:local
```

Abre `https://localhost:3002` y acepta el certificado local. La orden anterior
limita el acceso al propio host y no configura autenticación. Los datos se guardan
en el volumen `cutefish-fork-config`.

El paquete se llama `cutefish-compositor`, revisión `1.0-1+crystalglass.9`, e incluye
la aplicación, icono, lanzador, traducciones e interfaz D-Bus. `debian/README.fork`
documenta su procedencia. Para compilar un DEB fuera de Docker, utiliza Debian
Trixie con el repositorio Cutefish configurado como en `Dockerfile.webtop`, instala
los paquetes de `Build-Depends` y ejecuta:

```bash
DEB_BUILD_OPTIONS="parallel=4 nocheck" dpkg-buildpackage --build=binary --no-sign
```

La compilación es nativa para la arquitectura de la etapa; no hay rutas de
bibliotecas amd64/arm64 codificadas. Para construir ambas plataformas hace falta
un builder compatible o QEMU:

```bash
docker buildx build -f Dockerfile.webtop --platform linux/amd64,linux/arm64 \
  -t TU_REGISTRO/cutefish-fork-webtop:latest --push .
```

### Pruebas de esta integración

`crystal-glass/tests.cpp` verifica política de ventanas, alfa, daño y píxeles EGL
surfaceless, incluidos RGB importado y YUV. Se compila con
`-DCRYSTAL_GLASS_TESTS=ON`; no requiere habilitar toda la suite upstream.
`tests/crystal-glass-dbus.py` verifica validación, persistencia y perfiles antiguos.
Ejecuta esta prueba con HOME, XDG_CONFIG_HOME, XDG_RUNTIME_DIR y bus privados,
nunca sobre el bus del escritorio habitual:

```bash
cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/usr \
  -DCMAKE_BUILD_TYPE=Release -DCRYSTAL_GLASS_TESTS=ON
cmake --build build --target crystal-glass-tests --parallel 4
TASK_TEST_HOME="$(mktemp -d)"
mkdir -p "$TASK_TEST_HOME/config" "$TASK_TEST_HOME/runtime"
chmod 700 "$TASK_TEST_HOME/runtime"
HOME="$TASK_TEST_HOME" XDG_CONFIG_HOME="$TASK_TEST_HOME/config" \
  XDG_RUNTIME_DIR="$TASK_TEST_HOME/runtime" LIBGL_ALWAYS_SOFTWARE=1 \
  dbus-run-session -- python3 tests/crystal-glass-dbus.py \
  "$PWD/build/crystal-glass/crystal-glass-tests"
rm -rf "$TASK_TEST_HOME"
# La misma prueba aislada tiene un lanzador preparado:
tools/test-crystal-glass.sh build
python3 tests/remote-scroll-events.py
```

`tests/webtop-clipboard-integration.py` comprueba el portapapeles en una instancia
Webtop de prueba: ejecútalo como `abc`, con `/lsiopy/bin/python3` y el entorno de
la sesión Wayland. No se debe ejecutar sobre una sesión de usuario en uso. La
suite upstream y su aislamiento original en `tests/isolate.py` se conservan.

Validación local en **linux/amd64**: compilación completa, generación e instalación
del DEB `.9`, recursos/dependencias verificados, imagen final `healthy` sin
GCC/G++/Make/CMake/Ninja, pruebas Crystal Glass/D-Bus/EGL y scroll, y 148 pruebas
upstream seleccionadas de opciones, teclado, escena, animaciones, daño, captura,
cross-fade y portapapeles. En el contenedor final se han comprobado la aplicación
nativa, los cambios en caliente, exclusiones y persistencia, clics reales en
minimizar/cerrar, Chromium Wayland y pegado desde Selkies con Unicode y múltiples
líneas. Las pruebas gráficas usaron contenedores desechables independientes;
la compilación arm64 no se ha ejecutado en esta validación.

La prueba gráfica de ajustes está en `tests/webtop-crystal-settings.py`; requiere
un contenedor de prueba a 1600 × 1000, el usuario `abc` y `/lsiopy/bin/python3`.
Obtiene automáticamente el bus y el socket Wayland de su compositor. Para fijar
esa resolución al crear el contenedor de prueba, utiliza
`SELKIES_MANUAL_RESOLUTION=true`, `SELKIES_MANUAL_WIDTH=1600` y
`SELKIES_MANUAL_HEIGHT=1000`. Cambia sólo los ajustes de esa sesión de prueba y
restaura sus valores al acabar.
