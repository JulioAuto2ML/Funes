# 12 — Sockets unix denegados en el sandbox (7.36.0)

## El problema

El sandbox de scripts (Landlock + seccomp, aplicado por el trampolín `funes _exec`) no impedía que un hijo
se conectara a sockets unix de ruta. Landlock no controla `connect()` sobre un socket unix de ruta hasta la
ABI 9, la política base da lectura sobre `/run`, y `process_runner` pasaba `XDG_*`. En producción (ABI 6) un
script con `effects: none` se conectó a `$XDG_RUNTIME_DIR/bus`, `systemd/private`, `gnupg/S.gpg-agent` y
`funes.sock`, y con `systemd-run --user --wait touch ~/funes-escape-proof` creó un archivo fuera del sandbox:
escape total de Landlock, seccomp y cgroup, para cualquier script, servidor MCP stdio, `execute_shell` o PDF.

## Qué cambió

- **Seccomp** (`src/core/sandbox.cpp:103-155`): `socket(AF_UNIX, ...)` devuelve **EACCES** (el mismo errno que
  da Landlock, así que `sandbox_refusal_hint` ya lo reconoce). Compara solo la palabra baja de `args[0]`
  (el kernel lee `int family`). `socketpair()` no se filtra. Solo x86_64 y aarch64 (como el resto del filtro:
  otra ABI se mata; ninguna de las dos tiene `socketcall`; el bit x32 ya se rechaza). Con `unix_sockets`
  el bloque no se emite.
- **Política** (`sandbox.h`): `Policy::unix_sockets` (por defecto `false`), opción del trampolín `--unix`
  (`sandbox.cpp:206`, `process_runner.cpp:375`).
- **Scopes de Landlock** (`sandbox.cpp:236`): **ya existían** (el código ya ponía
  `scoped = ABSTRACT_UNIX_SOCKET | SIGNAL` para ABI >= 6 con el tamaño de attr correcto; el encargo asumía lo
  contrario). Lo nuevo: con el grant se levanta el scope abstracto y SIGNAL se mantiene siempre. Decisión:
  `unix: true` ya es entregar el bus de usuario (ruta), así que conservar el scope abstracto sería una
  distinción sin diferencia, y D-Bus puede caer a direcciones abstractas en algunas instalaciones.
- **Manifiesto** (`script_library.cpp:91-117, 339-345`): `unix: true|false` de primer nivel; también
  `access: {unix: true}` (así lo escribe un servidor MCP, porque comparten `parse_access`). Ausente = denegado;
  no-booleano = manifiesto rechazado. `script_policy` lo lleva a la política.
- **MCP stdio** (`mcp_launch.cpp`, `mcp_pool.cpp`): mismo campo en `access:`; entra en la clave del pool.
  Ningún agente actual lo usa.
- **Grant**: `restart_unit.yaml`, `unit_status.yaml`, `system_health.yaml`. Nada más.
  `execute_shell`, cron shell y PDF: sin grant.
- **Entorno** (`process_runner.cpp:279-311, 451-474`, `main.cpp:349`, `mcp_launch.cpp`): `child_environment(extra,
  session_bus)`; un hijo con política y sin grant no recibe `XDG_RUNTIME_DIR` ni `DBUS_SESSION_BUS_ADDRESS`
  (un `env:` explícito puede ponerlas). Las llamadas sin política (guardian, journal del host, staging)
  siguen igual. El filtro global de MCP las quita; un servidor MCP con grant las recibe de vuelta por `plan.env`.
- **`is_own_child` fail-open** (`src/core/local_peer.cpp`, el archivo está en `src/core/`, no `src/server/`):
  un `/proc/<pid>/stat` ilegible daba "padre 0" y el recorrido terminaba en `false` (admitido). Ahora
  `parent_of` devuelve -1 si no puede leer, y cualquier caso donde no se pueda demostrar que no es hijo
  (cgroup ilegible con cgroup de servicio configurado, eslabón ilegible, cadena de más de 64) devuelve `true` =
  rechazado. El rechazo ya se registraba con una línea `[sock] refused pid ...` en `local_socket.cpp`.
- **`funes script-run` / `script-learn`**: la línea final dice `, unix: granted` o `, unix: denied`.
- `observe.cpp`: la nota de learn sobre sockets unix ahora dice que hace falta `unix: true`.
- Docs: CLAUDE.md, src/core/README.md, scriptlib/README.md, src/core/tools/README.md, ROADMAP; versión 7.36.0.

## Tests (tests/test_sandbox.cpp, tests/test_local.cpp)

Contenedor: **Landlock ABI 7**, corre como root. **Todos los tests nuevos corrieron de verdad, ninguno se
saltó** (los skip por ABI < 6 existen y avisan en voz alta). Lo único saltado, como antes, es el chequeo de
`/proc/<pid>/environ` por correr como root (preexistente).

| Test | Qué prueba |
|---|---|
| `test_unix_sockets_are_denied_by_default` | control sin política: socket y connect funcionan; con política sin grant `socket(AF_UNIX)` = EACCES y la conexión a un listener del test también; `socketpair` funciona y transporta bytes |
| `test_unix_grant_allows_connect` | con grant: socket, connect al listener y socketpair funcionan; `--unix` solo aparece en los args con grant |
| `test_abstract_sockets_are_scoped` | control sin sandbox conecta a un socket abstracto del padre; con grant (scope levantado) conecta; sin grant ni llega a crear el socket; y el scope solo (hijo con Landlock puro, sin seccomp) recibe EPERM |
| `test_signal_scope_survives_the_unix_grant` | `kill -0` al servidor falla con y sin grant (control: sin sandbox funciona) |
| `test_session_bus_variables` | sin grant no hay `XDG_RUNTIME_DIR`/`DBUS_SESSION_BUS_ADDRESS`; con grant o sin política sí; `env:` explícito gana |
| `test_manifest_unix_field` | true/false/ausente; `access.unix`; `maybe`, `[1]`, `3` rechazados; los 3 scripts reales lo tienen y ningún otro de `scriptlib/`; `parse_access` para MCP |
| `test_script_unix_end_to_end` | por `run_script`: mismo script Python, sin `unix:` falla con "Permission denied", con `unix: true` conecta |
| `test_own_children_are_refused` (extendido) | peer sin `/proc`, `stat` basura, padre faltante, cgroup vacío: todos rechazados; cadena legible hasta init sigue admitida |

Resultados: `ctest` 84/85 (solo falla `cgroup`, esperado en el contenedor: sin bus systemd);
`bash tests/integration.sh` pasa completo. Compilación sin warnings.

## Lo que no pude hacer / límites

- No probé en producción ni con un systemd real: que `systemctl --user` funcione con el grant (rutas, y que no
  necesite algo más de `/run`) hay que verlo con `funes script-run unit_status --user julio` en yoda.
- ABI 7 aquí; la ABI 6 de yoda tiene los mismos scopes, pero no la corrí.
- No hay otro camino a un socket unix para un hijo sin grant que yo conozca: el fd heredado está cerrado
  (`close_fds_above_stdio`), y `socketpair` no alcanza nada externo. No auditado: un binario setuid dentro del
  sandbox (`no_new_privs` lo impide).

## Qué puede romperse en producción (revisar al desplegar)

1. **`speak`** (`scriptlib/speak.py`, `paplay`) habla con el socket de PulseAudio
   (`/run/user/<uid>/pulse/native`). Por instrucción no le di el grant, así que **`speak` va a fallar con
   "Permission denied"** (y lo mismo cualquier uso de `bluetoothctl`, que usa D-Bus). Si hay que mantenerlo:
   `unix: true` en `speak.yaml` — ojo, eso le da todo el bus de sesión, no solo PulseAudio. Decisión del dueño.
2. **`journal`** (`journalctl --user`) lee los archivos del journal directamente; no debería necesitar socket,
   pero no lo pude verificar sin yoda. Si falla, es candidato a `unix: true`.
3. **Resolución de nombres**: glibc puede intentar `nscd` o `nss-resolve` (systemd-resolved por varlink/D-Bus)
   con un socket unix; fallar con EACCES debería caer al siguiente módulo (`dns` con el stub 127.0.0.53 por
   UDP), pero conviene mirar `news_headlines`, `tv_art`, `probe_internet` en el primer arranque. `syslog()` falla
   en silencio.
4. **MCP stdio** (gmail/imap en Node, whatsapp en `uv`/Python, rss-reader con `npx`): ninguno usa sockets unix
   por lo que vi (Node usa `socketpair` para sus hijos, permitido); se prueba con `funes mcp-probe <agente>`.
   Ya no reciben `XDG_RUNTIME_DIR` (afecta a quien guarde cachés bajo ese directorio; `npx` usa HOME).
5. Hijos con política y sin grant pierden `XDG_RUNTIME_DIR`: `speak.py` lo reinstala él mismo, pero un script
   que lo necesite debe declararlo en `env:`.
6. `funes.sock`: el `is_own_child` fail-closed también rechaza a un cliente legítimo si `/proc` no se puede leer
   (p. ej. `hidepid`), con una línea en el journal; `funes ask` normal no se ve afectado.
