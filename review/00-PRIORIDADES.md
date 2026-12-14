# Code review de Funes — 2026-12-14 → prioridades

Seis revisores (Sonnet) en paralelo, uno por área; informes completos en
`review/01..06-*.md`. Base: build sin warnings, 76/78 tests. `cgroup` falla
porque el contenedor no tiene systemd; `sandbox` (test_sandbox.cpp:120) falla
porque el contenedor corre como **root**, que salta la regla de ptrace de
Landlock: el código no tiene bug, el test debería saltarse ese check con `geteuid()==0`.

Las marcadas ✔ las verifiqué yo leyendo el código; el resto es criterio del
revisor, leído pero no re-verificado. Nadie corrió exploits end-to-end.

## Tanda 1 — arreglar ya (casi todo esfuerzo S)

| # | Qué | Dónde | Por qué primero |
|---|-----|-------|-----------------|
| 1 ✔ | **XSS persistente**: `escapeHtml` no escapa `"`; el link markdown mete la URL cruda en `href="…"` | `ui/app.js:347-358` | Texto de una web/email repetido por el modelo → JS en el origen de Funes → puede mandar "aprobar N" por ti. Anula el effects gate entero. Sin CSP. |
| 2 ✔ | **`userdel` deja todo y el id se reutiliza** (`INTEGER PRIMARY KEY` sin AUTOINCREMENT; borra solo la fila) | `users.cpp:116,303`; `main.cpp:576` | Lo encontraron 3 revisores por separado. El siguiente `useradd` hereda memorias, archivos y cron jobs del borrado; mientras tanto sus jobs siguen corriendo con permisos de miembro (el comentario dice "ninguno"). |
| 3 ✔ | **`dispatch_tool` no comprueba que la tool esté en el allowlist del agente**; solo permisos del usuario | `agent.cpp:209-256` | Una llamada rescatada de prosa (o nativa) a `execute_shell`/`schedule_job` corre si el *usuario* puede, aunque el agente no la tenga. El propio comentario de esa función describe este riesgo y luego no lo cierra. |
| 4 ✔ | **fds sin CLOEXEC**: `pipe()` en process_runner y en cpp-mcp; el trampolín no hace `close_range` | `process_runner.cpp:160`, `mcp_stdio_client.cpp:351` | Un script sandboxed de cualquier cuenta hereda la pipe al stdin del MCP de WhatsApp/IMAP y le escribe `tools/call`. Landlock no mira fds abiertos. Fix: `pipe2(O_CLOEXEC)` + `close_range(3,…)`. |
| 5 ✔ | **Newsletter: envío parcial = "Nothing was sent" → reenvío a todos** | `publishing/send_newsletter.py:100-130`, `issue.cpp` | Una dirección mala en la línea 40 → los 39 primeros lo reciben de nuevo en cada reintento. Afecta a gente real. |
| 6 ✔ | **`run_job_now` ignora `running`** y no hay lock entre publicaciones | `cron_runner.cpp:290-306`; `issue.cpp`, `post_tweet.py` | Junto con el #5: doble envío/doble post. Fix: `UPDATE … SET running=1 WHERE running=0` + `flock`. |
| 7 | **Uploads siguen symlinks** (no pasan por `fsguard::resolve`) | `api.cpp:1168-1277` | Lo encontraron 2 revisores. Un symlink plantado en el workspace (shell/script del miembro) + upload = escribir como el servidor en `agents/`, `scripts/`, `~/.ssh`. |
| 8 ✔ | **La aprobación de `schedule_job` muestra solo nombre y horario**, no task/agent/command | `proposal_text.cpp:53` | Apruebas "Backup (0 8 * * *)", el task es el del atacante, y el job corre sin gate para siempre. |
| 9 ✔ | **`result_id` se pierde al recortar**: JSON ordena claves alfabéticamente, `head` (1000 B) va antes de `result_id`; el trim deja 400 B | `result_store.cpp:45`, `context_budget.cpp:21` | La recuperación documentada (`read_result`) no existe en la práctica. Fix de una línea. |
| 10 | **Caídas del servidor por input**: JSON mal tipado en `funes.sock` → `std::terminate`; `std::regex` sobre una URL de 30-40 KB → stack overflow; `web_fetch` sin límite de cuerpo ni deadline → OOM | `local_socket.cpp:92`, `net_guard.cpp:18`, `page_text.cpp:201` | Disponibilidad. Cualquier página inyectada puede tumbar Funes. |

## Tanda 2 — decisiones de diseño (el modelo de taint tiene agujeros)

No son bugs de una línea; son sitios donde lo que dice CLAUDE.md promete más de
lo que el código cumple. Conviene decidir la política antes de parchear:

- **El taint no viaja por memorias, workspace ni delegaciones fallidas** (`agent.cpp:462`, `memory_provenance.cpp`). Email → hecho extraído tainted → recall en una run limpia → acto sin gate. Dos revisores llegaron aquí por caminos distintos.
- **Runs programadas exentas del gate aunque hayan leído fuera** (`agent.cpp:232`). "Resume mi inbox" aprobado una vez puede crear jobs nuevos.
- **`web_fetch`/`web_search` son `Effect::None`** → canal de exfiltración en runs tainted. Además `effects.cpp:44` pone `None` por defecto a built-ins no listados; CLAUDE.md dice "absent = external".
- **Sandbox puede `connect()` a cualquier socket unix** (`$XDG_RUNTIME_DIR/bus`, `systemd/private`) → `systemd-run --user` sale del sandbox y del cgroup. Landlock < ABI 9 no lo cubre.
- **`create_agent overwrite=true` borra claves que no sabe emitir** (`shared_identity`, `require_tools`, `scripts`, `access`) → reabre el agujero de 7.15 sin que nadie lo vea (`agent_builder.cpp:26`).
- **`is_own_child` falla abierto** si el peer ya salió o se re-parentó (`local_peer.cpp:57`). Con cgroups queda solo la carrera.

## Tanda 3 — robustez (P2, cuando toque cada área)

- Cron: `0-7` = solo domingo y `1-7` rechazado; DST dispara dos veces o salta (irrelevante si yoda no tiene DST); `once` se consume aunque falle; catch-up en avalancha tras caída.
- Guardian: `deshacer N` sin límite de antigüedad (resetea semanas); deploy interrumpido queda inconsistente; no hace backup de `memory.db`.
- Auth: `passwd` no revoca sesiones y los tokens expirados nunca se purgan; blob de permisos malformado = todos los agentes (falla abierto); el throttle de login detrás de `tailscale serve` comparte una sola IP y bloquea a todos; además permite enumerar usuarios por timing.
- Memoria: volver a decir un hecho que alguna vez fue superseded/archived no hace nada (`INSERT OR IGNORE` devuelve la fila retirada, ✔); la consolidación puede fusionar memorias `user` y perder su protección, y compite con `forget`.
- Julio: el modelo puede bajar `min_items` / apagar dedup en `publish_issue`; `.env` de LinkedIn se reescribe in-place (truncar → crash = credenciales perdidas).
- Incidentes: flapping = 2 WhatsApps por oscilación; la tabla no se poda.
- `resolve_jid` no lee `locale` → WhatsApp siempre en inglés.

## Docs que mienten (arreglar doc o código)

- "el especialista nunca ve la conversación": carga los últimos 10 turnos (`agent.cpp:498`).
- "depth-2 cap": son 3 saltos, y A→B→A se permite.
- "revocar el grant para el timer": no si se borra el usuario.
- "absent effect = external": falso para built-ins.
- `ToolContext` usa `user_id=1` por defecto: la garantía "no compila sin user_id" vale para MemoryStore, no aquí.
- `funes.service` dice que `FUNES_ALLOW_SHELL=1`; el conf trae `0`.

## Lectura crítica

1. **Patrón dominante**: las capas de seguridad son buenas *dentro* de sí mismas
   y fallan *en las costuras*: borrado de usuario × cron, aprobación × scheduler,
   allowlist × rescate de prosa, sandbox × fds heredados. Para la próxima feature,
   la pregunta útil no es "¿esta capa es correcta?" sino "¿qué otra capa asume algo
   de esta?".
2. **Faltan tests de composición**. Cada hallazgo de la tanda 1 tiene tests
   unitarios verdes en sus dos mitades por separado (ej. preview y trim de
   `result_id`). `test_user_isolation` no prueba `userdel`.
3. **Ojo con mi sesgo y el de Sonnet**: suele inflar severidades y no
   ejecutó nada end-to-end. El #1, #2, #3, #4, #5 y #9 los confirmé en el código;
   las TOCTOU y la del socket unix necesitan una prueba real antes de
   gastar tiempo en ellas.

**Orden sugerido**: 1 → 4 → 3 → 2 → 5+6 → 9 → 8 → 10 → 7. Todo esfuerzo S salvo
el 2 y el 5 (M). Probablemente 1-2 días para toda la tanda 1.
