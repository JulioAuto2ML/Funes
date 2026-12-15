# Code review de Funes → arreglos (7.32.1)

Rama `claude/friendly-euler-athpnc`, un commit por punto, cada uno pusheado.
Método por punto: volver a verificar el hallazgo en el código, escribir un test
que falle, arreglar, correr la suite entera. Versión subida a **7.32.1**
(`CMakeLists.txt`, `docs/ROADMAP.md`).

## Resultado final

- `cmake --build build`: sin warnings.
- `ctest`: **79/80 pasan**. Falla solo `cgroup` (ambiental: `SKIP: no delegated
  cgroup (/sys/fs/cgroup/ is not writable — the unit needs Delegate=yes)`, sale
  con error). `sandbox`, que fallaba en la línea base, ya pasa (ver B.2).
  La línea base era 76/78 (cgroup + sandbox); los 2 tests nuevos son
  `markdown_ui` y `fd_inherit`.
- `bash tests/integration.sh`: **402 checks ok, 0 FAIL**, "all tests passed".

## Tanda 1

| # | ¿Verificado? | Arreglo | Archivos | Test | Commit |
|---|---|---|---|---|---|
| 1 XSS + CSP | Sí: `escapeHtml` no escapaba `"`/`'`, el href iba crudo | Render de markdown a `ui/markdown.js`: escapa `& < > " '`, solo `http(s)` vía `new URL()`, href re-escapado. CSP estricta (`script-src 'self'`, `object-src 'none'`, `frame-ancestors 'none'`, …) + `nosniff` en todo lo estático; la UI no tiene inline scripts/estilos/handlers | `ui/markdown.js`, `ui/app.js`, `ui/index.html`, `src/server/api.cpp`, `ui/README.md` | `tests/ui/test_markdown.js` (ctest `markdown_ui`, tokenizador de atributos como el del navegador; el renderer viejo falla); integración comprueba la cabecera CSP | 311fc8d |
| 4 fds heredados | Sí: `pipe()` sin CLOEXEC en process_runner y cpp-mcp; el trampolín no cerraba nada | `pipe2(O_CLOEXEC)`, stdin = `/dev/null`, `close_fds_above_stdio()` (`close_range`, con fallback) en el hijo y al entrar al trampolín; mismo parche en el cliente stdio de cpp-mcp (marcado "Funes patch") | `process_runner.{h,cpp}`, `third-party/cpp-mcp/src/mcp_stdio_client.cpp`, `third-party/README.md`, `src/core/tools/README.md` | `tests/test_fd_inherit.cpp` (`fd_inherit`): dos MCP en el pool + una pipe suelta; hijo MCP, `run_argv` y shell ven solo 0,1,2 (antes `[3,4,6,7]`) | 9874b7b |
| 3 tool fuera del allowlist | Sí | `FunesAgent::offers()`; `dispatch_tool` rechaza primero (antes del gate) lo que no está en el schema de la run; `execute_proposal` usa lo mismo | `agent.{h,cpp}`, `CLAUDE.md`, `src/core/README.md` | escenario `offlist-call` en `tests/mock_llm.py` + integración: `remember` en prosa a un agente sin `remember` → rechazo en el historial y la memoria NO se guarda (antes se guardaba) | 046e10b |
| 2 userdel / id reusado | Sí | Ids explícitos: `next_user_id()` = 1 + máx(users, `retired_user_ids`, todo `user_id` en cualquier tabla) — cubre bases previas a 7.32.1; `delete_user` deja lápida y borra los `cron_jobs` del usuario; `Permissions::none()` para dueño inexistente en cron; `userdel` dice qué datos quedan (no se purgan) | `users.cpp`, `permissions.{h,cpp}`, `main.cpp`, `user_cli.cpp`, `api.cpp`, `CLAUDE.md` | `test_user_isolation`: `test_a_deleted_account_is_never_inherited`, `test_pre_7_32_1_database_does_not_reuse_ids`, `test_first_account_is_still_one`, `test_no_permissions_means_none` | 47f71f6 |
| 5+6 newsletter parcial, locks, cron | Sí | `send_newsletter.py`: ledger por destinatario (fsync), errores por destinatario, reconexión una vez, exit 0/3/1; `publish_issue.py`: lock por número de edición, "partial" (no "blocked") si el ledger tiene algo, 4 = ocupado, 5 = ya enviado, reintento solo al resto; `post_tweet.py`: lock; `issue.cpp`: `IssueLock` (flock) antes del chequeo de ya-enviado, `--lock-held`, mapeo de códigos; `MemoryStore::claim_cron_job` (`UPDATE … WHERE running=0`) en el poller y en `run_job_now` | `publishing/{send_newsletter,publish_issue,post_tweet}.py`, `src/julio/issue.{h,cpp}`, `memory.{h,cpp}`, `cron_runner.cpp`, `publishing/README.md` | `publishing/tests/test_send_newsletter.py` (`PartialSend`), `test_publish_issue.py` (parcial, ledger, ocupado, ya enviado), `test_post_tweet.py` (lock), `tests/julio/test_issue.cpp` (outcome + lock), `test_cron_tool.cpp::test_run_job_now_refuses_a_running_job` | fa052da |
| 9 `result_id` perdido al recortar | Sí | preview con `ordered_json`: `result_id, tool, bytes, note, head, tail` | `result_store.cpp` | `test_context_budget.cpp::test_a_trimmed_preview_still_names_its_result` (fallaba antes) | ce73b20 |
| 8 texto de aprobación | Sí | `describe_args()`: secretos redactados (`redact_secrets`), las claves que deciden el efecto primero y enteras; `schedule_job` muestra kind, once, agent+task / comando / script+args completos; `execute_shell` entero | `proposal_text.{h,cpp}`, `tool_log.{h,cpp}` | `test_fix_incident.cpp::test_approval_shows_what_decides_the_effect` | 4dd9e76 |
| 10a `funes.sock` mal tipado | Sí | `parse_local_request` con chequeo de tipos y parse sin excepción; hilo con `try/catch(...)`; `dump` con `replace` | `local_peer.{h,cpp}`, `local_socket.cpp` | `test_local.cpp::test_request_fields_are_typed`; integración manda `{"message":5}` y comprueba rechazo + servidor vivo | a989963 |
| 10b regex de URL + fetch sin límite | Sí (`std::bad_alloc` con cuerpo infinito en el test, antes del fix) | `parse_http_url` a mano (≤8 KB, sin controles/espacios, puerto 1–65535, fragmento descartado); `bounded_fetch.h`: tope de bytes (`FUNES_FETCH_MAX_BYTES`, 2 MB; 8 KB en las tools HTTP generadas, que solo mostraban 8 KB) y un deadline para todos los saltos (`FUNES_FETCH_DEADLINE_SECONDS`, 60) | `net_guard.{h,cpp}`, `bounded_fetch.h` (nuevo), `page_text.cpp`, `http_tool_runtime.cpp`, `src/core/tools/README.md` | `test_web_fetch.cpp`: `test_url_parsing_is_bounded`, `test_fetch_has_a_size_cap_and_a_deadline` (cuerpo infinito → "larger than", goteo → "did not finish within") | 136d6e7 |
| 7 uploads por symlink | Sí (la integración escribía "pwned" fuera del workspace antes del fix) | `fsguard::write_confined`: `openat` + `O_NOFOLLOW` por componente, rechaza destino que no sea archivo regular con un solo enlace (también hardlinks), comprobado antes de truncar; usado por `/api/upload` y `/api/upload-batch` | `fs_guard.{h,cpp}`, `api.cpp`, `src/core/tools/README.md` | `test_file_tools.cpp::test_write_confined_refuses_links`; integración: carpeta symlink y archivo symlink → `could not write`, destino intacto | 81f5200 |

## Sección B

| Punto | Decisión | Commit |
|---|---|---|
| `create_agent overwrite` borra claves | Se lee el YAML existente; si tiene claves que la tool no sabe emitir (`shared_identity`, `scripts`, `require_tools`, …), un MCP en forma de mapa, o no parsea → rechazo nombrando las claves, archivo intacto. Prompt de `agent-doctor` dice parar y pasar la edición a una persona. Test: `test_meta_tools.cpp::test_create_agent_refuses_to_drop_keys` | 4e168c6 |
| `test_sandbox.cpp:120` | Se salta el check de environ con `geteuid()==0`, con mensaje. Nota: el comentario NO afirma el mecanismo — con Landlock ABI 7 activo, como root el `cat environ` pasa mientras el `open` de `/proc/<pid>/mem` sigue rechazado; no lo dejé explicado del todo | faa3e3f |
| "el especialista nunca ve la conversación" | **Arreglado el código**: una run `Persist::None` ya no carga `recent_turns` (delegación y cron). Los origins de esos turnos siguen contando para el gate (fail-closed). Test: `test_delegation.cpp::test_specialist_does_not_see_the_conversation` (mock que graba los requests) | 2f34b2c |
| depth-2 vs 3 + A→B→A | **El tope se queda en 3 y se cambió la doc**: el pipeline VoC usa los tres saltos (funes → voc-researcher → council-chair → council-panelist), bajarlo a 2 lo rompería. **Ciclos rechazados** con una cadena `thread_local` por hilo. Test: `test_a_delegation_cycle_is_refused` | fcd174a |
| built-in sin listar = `None` | Antes de cambiar el default listé **todos** los built-ins (core + julio + `arxiv_validator`), los `none` incluidos; `harvest_candidates` = workspace (escribe el pool; no cambia el comportamiento). Sin listar → external. `test_effects.cpp::test_every_builtin_is_classified` registra los packs como `main()` y falla si falta alguno | a0082ea |
| `funes.service` FUNES_ALLOW_SHELL | Comentario corregido (el conf trae 0 desde 5.0.1) | da4a511 |
| `ToolContext` user_id=1 | **Arreglada la doc, no el código**: quitar el default toca cada `ToolContext` posicional de los tests (el parámetro va detrás de dos con default). CLAUDE.md y `tools.h` dicen ahora que aquí la garantía no aplica y qué sitios de producción lo ponen | da4a511 |

Versión: 7.32.1 en el commit de este informe.

## Decisiones para el dueño

1. **Datos de una cuenta borrada**: se conservan (inalcanzables, el id no se
   reusa nunca); `userdel` lista qué queda por tabla y el directorio de
   workspace. No hay purga — si quieres un `userdel --purge`, es otra pieza.
2. **Profundidad de delegación**: me quedé en 3 por VoC. Si VoC no debe
   colgar de `funes`, se puede bajar a 2.
3. **Newsletter "partial"**: `post_tweet.py` sigue negándose a postear una
   edición `partial` (conservador). El reintento de un parcial manda la misma
   edición al resto, gracias al ledger; ver nuevo hallazgo 2.
4. **`ToolContext` sin default**: vale la pena hacerlo en una pasada mecánica
   sobre los tests.

## No hecho (fuera de alcance, Tanda 2 y 3)

Tanda 2 sin tocar: taint por memorias/workspace/delegación fallida, runs
programadas exentas del gate, `web_fetch`/`web_search` como exfiltración,
`connect()` a sockets unix desde el sandbox, `is_own_child` que falla abierto.

Tanda 3 — arreglos triviales y sin riesgo que dejaría para la próxima pasada:
- `passwd` no revoca sesiones (borrar `auth_tokens` del usuario al cambiar la clave) y los tokens expirados nunca se purgan.
- Blob de permisos malformado = todos los agentes: debería ser `Permissions::none()` (ya existe desde este cambio).
- Cron: `0-7` (solo domingo) y `1-7` rechazado en el día de la semana.
- `INSERT OR IGNORE` que devuelve una memoria superseded/archivada al re-decir el hecho.
- `.env` de LinkedIn reescrito in-place: escribir a temporal + `rename`.
- `resolve_jid` no lee el `locale` → WhatsApp siempre en inglés.
- Tabla de incidentes sin poda.

## Hallazgos nuevos durante el trabajo

1. `weekly_carousel.py` no toma el lock de posts que ahora toma `post_tweet.py`.
2. Un reintento de un envío parcial con una *selección distinta* (si el curator
   rehace la edición) mandaría otra edición al resto: el ledger es por archivo
   html; conviene comprobar que se reintenta el mismo html.
3. Con `claim_cron_job`, `run_job_now` (y por tanto la acción `act` de
   `heal.yaml` sobre los jobs del newsletter) recibe "already running" si el job
   está corriendo — correcto, pero el runner de heal lo contará como intento.
4. Los resultados MCP solo leen `content[0]` (se pierde el resto si un servidor
   devuelve varios bloques).
5. La cadena de delegación es `thread_local`: correcta hoy (la sub-run es
   síncrona en el mismo hilo); si alguna vez se ejecutan tools en paralelo en
   otro hilo, tanto el tope como el chequeo de ciclos se pierden.
6. `bounded_fetch` aplica el tope después de descomprimir (bien para memoria),
   y el deadline se comprueba al llegar datos; un servidor que no manda nada
   está acotado por el `read_timeout` de 20 s por lectura.
