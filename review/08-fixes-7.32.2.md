# Code review de Funes → arreglos, segunda tanda (7.32.2)

Rama `claude/friendly-euler-athpnc`, un commit por punto, cada uno pusheado.
Método por punto: volver a verificar el hallazgo en el código, escribir un test
que falle, arreglar, correr la suite entera. Versión subida a **7.32.2**
(`CMakeLists.txt`, `docs/ROADMAP.md`).

## Resultado final

- `cmake --build build`: sin warnings.
- `ctest`: **79/80 pasan**. Falla solo `cgroup` (ambiental: el contenedor no tiene
  systemd ni un cgroup delegado), igual que en la línea base.
- `bash tests/integration.sh`: **411 checks ok, 0 FAIL, "all tests passed"**.

Todos los puntos se verificaron en el código antes de tocarlos. Ninguno resultó
ser un error del revisor; el 14 estaba resuelto a medias (ver abajo).

## Puntos

| # | ¿Verificado? | Arreglo | Archivos | Test | Commit |
|---|---|---|---|---|---|
| A1 purge | Sí: `userdel` dejaba memorias, vectores, turnos, archivos para siempre, sin forma de borrarlos | `MemoryStore::purge_user(id, apply)`: en una transacción `BEGIN IMMEDIATE`, vectores de `vec_memories` (por `user_id` y por join con `memories`, uno a uno por `memory_id`), luego `memories` (los triggers vacían FTS, el cascade vacía `memory_links`), luego toda tabla con columna `user_id` (`tables_with_user_id()`). `fs_guard::purge_account_dir`: solo un hijo directo del root del workspace, nunca un symlink ni algo que no sea directorio. CLI: `funes user-purge <id> [--apply]` y `userdel <u> --purge [--apply]`; sin `--apply` es dry run completo, con conteo por tabla y bytes. `--apply` se niega si el id está vivo, no está retirado o es ≤0 | `memory.{h,cpp}`, `users.{h,cpp}` (`is_retired`), `sqlite_util.h`, `tools/fs_guard.{h,cpp}`, `src/server/user_cli.{h,cpp}`, `main.cpp`, `src/server/README.md`, `CLAUDE.md` | `test_user_isolation`: `test_purge_removes_one_account_and_nothing_else`, `test_purge_workspace_dir`; integración: `user-purge` dry run / id vivo / apply | 3495b25 |
| A2 LinkedIn tras envío parcial + lock del carrusel | Sí: `load_sent_issue` aceptaba solo `sent`; `weekly_carousel.py` no tomaba el lock | `SENT_STATUSES = ("sent","partial")`; el carrusel toma `lock_posts(...)` y sale con `EXIT_BUSY` (6) si está tomado | `publishing/post_tweet.py`, `publishing/weekly_carousel.py`, `publishing/README.md` | `test_post_tweet.py::test_a_partial_send_is_posted`; `test_weekly_carousel.py::test_a_partial_send_counts`, `test_a_run_waits_for_the_lock_and_posts_nothing` | 307d6bc |
| B3 passwd / tokens expirados | Sí | `set_password` cambia el hash y borra los `auth_tokens` del usuario en una transacción; hilo que llama `purge_expired_tokens` al arrancar y cada 12 h | `users.cpp`, `main.cpp`, `user_cli.cpp`, `CLAUDE.md` | `test_users.cpp::test_set_password` (sesión vieja deja de valer) | cb62be7 |
| B4 permisos malformados | Sí: JSON roto → defaults de miembro (todos los agentes) | `Permissions::invalid_reason()`; blob inválido → `Permissions::none()` + log; `""` sigue siendo los defaults; `funes perms` se niega a guardar un blob inválido y el listado muestra `MALFORMED` | `permissions.{h,cpp}`, `user_cli.cpp`, `CLAUDE.md` | `test_permissions.cpp::test_malformed_json_fails_closed` (reemplaza a `test_malformed_json_falls_back_to_defaults`); integración | fa5858c |
| B5 cron | Sí: `1-7` rechazado, `0-7` = solo domingo, `1x` aceptado como 1 (`stoi`), 29-feb no se encontraba (límite de búsqueda de un año a minuto) | `whole_number()` (`from_chars`, todo consumido, ≤4 chars); el 7 se pliega a 0 por valor dentro de rangos/pasos; `next_run_after` salta días enteros (`mktime` a medianoche) y horas enteras, límite de 8 años | `cron_schedule.{h,cpp}` | `test_cron_schedule.cpp`: rangos con 7, números enteros, 29-feb (2026-03-10 → 2028-02-29; 2028-02-29 00:01 → 2032) | 99c9411 |
| B6 `remember` y fila retirada | Sí: `INSERT OR IGNORE` caía en la fila superseded/archivada y el hecho re-dicho quedaba invisible | Ver "Decisiones" abajo | `memory.{h,cpp}`, `CLAUDE.md` | `test_memory.cpp::test_restating_a_retired_fact_revives_it` (Madrid→Lisboa→Madrid; email no revive; `extracted` no revive lo que un `user` reemplazó; archivadas; taint) | 59fe8bc |
| B7 `resolve_jid` sin locale | Sí | el SELECT lee `u.locale` | `users.cpp` | `test_users.cpp::test_jid_mapping` | e030430 |
| B8 `.env` de LinkedIn | Sí; y además el unit `linkedin-callback` monta **solo el archivo** con el directorio de solo lectura, así que un `rename` ahí es imposible | temporal en el mismo directorio + `os.replace` + fsync del dir; si falla (bind mount), journal en `linkedin/env.next`, escritura in-place, borrar journal; `recover_env()` al arrancar cada comando | `publishing/linkedin_token.py`, `scripts/linkedin-callback.service` (comentario) | `test_linkedin_token.py::SaveEnv` (4 tests) | 1eebd70 |
| B9 jobs `once` | Sí: un `once` que fallaba quedaba `done_at` | columna `once_failures`; un fallo *programado* se reintenta en el próximo match, hasta 3 (`MAX_ONCE_ATTEMPTS`), anotado en `last_output`; `run_job_now` no cuenta ni consume | `memory.{h,cpp}`, `cron_runner.cpp`, `CLAUDE.md` | `test_cron_tool.cpp`: `test_a_failed_one_shot_is_retried_then_given_up`, `test_run_job_now_does_not_consume_a_one_shot_that_failed` | b4386d9 |
| B10 undo del guardian | Sí: deshacer un deploy viejo hacía `git reset` a un commit anterior a deploys posteriores; `watch()` podía pisar un undo; `restore()` borraba antes de validar | `stale_deploy()`: rechaza si hay un deploy más nuevo abierto/aplicado/confirmado o si HEAD ya no es el del deploy; `--force` solo desde la CLI (WhatsApp y `guardian.cpp` nunca); `watch()` recarga bajo el lock; `restore()` valida todos los miembros antes de borrar; el deploy registra `new_head` | `scripts/funes_guardian.py`, `CLAUDE.md` | `scripts/tests/test_funes_guardian.py`: 6 tests nuevos | 9a570d6 |
| B11 backup de la DB | Sí: un deploy no copiaba `memory.db` | `backup_db(n)` con la API de backup de sqlite3 desde una conexión `mode=ro`, a temporal + `os.replace`; se guardan las 3 últimas; el undo de un deploy dice dónde está la copia (no la restaura); si falla el backup, no hay deploy | `scripts/funes_guardian.py`, `CLAUDE.md` | `test_a_deploy_backs_up_the_database_and_undo_says_where`, `test_only_the_last_few_database_copies_are_kept`, `test_deploy_with_nothing_new_is_not_a_change` ampliado | 0a97dab |
| B12 incidentes | Sí: cada recaída abría un incidente nuevo y avisaba dos veces; la tabla nunca se podaba | un incidente resuelto hace <30 min se reabre (`Transition::Reopened`, columna `reopened`); el aviso de resuelto de un reabierto se retiene hasta 30 min resuelto; `prune_resolved` borra resueltos de >90 días, una vez al día | `incidents.{h,cpp}`, `probes.{h,cpp}`, `CLAUDE.md` | `test_incidents.cpp`: `test_a_flapping_check_is_one_incident`, `test_old_resolved_incidents_are_pruned` (y un test existente ajustado al nuevo intervalo) | 8294060 |
| B13 heal "already running" | Sí | `ActResult{ok, out, attempted}`; el runner de `act` consulta si el job (`run_job_now`) ya corre y entonces devuelve `attempted=false`: no cuenta para los 2 intentos diarios | `heal.{h,cpp}`, `main.cpp` | `test_heal.cpp::test_a_retry_that_started_nothing_does_not_count` | 10516d3 |
| B14 ledger del newsletter | En parte: `publish_issue.py` ya pasaba `--ledger runs/<pub>/<fecha>.sent` (por edición). Faltaba: notar que el contenido cambió, y el default a mano era por archivo html | `content_digest(subject, html)` guardado en `<ledger>.sha256` en el primer intento; un reintento con ledger no vacío y otro digest imprime `CONTENT CHANGED: …` y lo marca en el reporte; `publish_issue.py` lo pasa a `record["note"]`; `--publication ID` da el ledger por edición a mano | `publishing/send_newsletter.py`, `publishing/publish_issue.py`, `publishing/README.md` | `test_send_newsletter.py` (3), `test_publish_issue.py` (1) | 0c4fff3 |

## Decisiones para revisar

1. **B6, revivir un hecho retirado.** Re-decir un hecho cuya fila está
   superseded o archivada la revive si (a) la fila está tainted o la
   re-afirmación no lo está, y (b) no hay un reemplazo vivo que la
   re-afirmación no podría retirar (mismas guardas que `supersede`: tainted no
   retira untainted, solo `user` retira `user`). Al revivir: se limpian
   `superseded_by`/`archived`; si la re-afirmación es limpia, la fila pasa a
   `tainted=0` (y su `origin` al nuevo); si viene de `user`, la fila pasa a
   `source='user'`; el reemplazo queda superseded por la fila revivida; se
   agrega el vector si faltaba. Es decir, un hecho re-dicho por la persona
   *sube* de procedencia. Un email que repite un hecho retirado no lo revive.
2. **Purge.**
   - `userdel --purge --apply` son dos transacciones (borrar la cuenta, luego
     purgar). Si la segunda falla, la cuenta ya está retirada y
     `user-purge <id> --apply` termina el trabajo.
   - `--purge` sin `--apply` no borra *nada*, ni la cuenta: es un dry run de las dos cosas.
   - Las tablas sombra de vec0 no tienen `user_id`; se vacían a través de
     `vec_memories`. `data_left_by` (el listado de `userdel`) no las cuenta.
   - Los directorios de staging de propuestas del usuario no se tocan; los
     limpia el prune de staging.
   - `host_events.memory_id` apunta solo al pool de `machine`, no a cuentas
     de personas, así que no se toca.
3. **B4** cambia a propósito un test existente: antes se afirmaba que un blob
   roto caía a los defaults (abierto); ahora cae a `none()`.
4. **B8**: con el bind mount del unit, el `rename` atómico no es posible; el
   fallback es journal + escritura in-place + recuperación al arrancar. Fuera
   del unit (CLI, cron) sí es atómico.
5. **B9**: "reintentar en el próximo match" significa que un recordatorio
   anual (expresión sin año) que falla se reintenta… un año después. Un fallo
   en una corrida manual (`run_job_now`) no cuenta como intento.
6. **B12**: solo se retiene el aviso de *resuelto* de un incidente reabierto;
   reabrir no vuelve a correr heal (no se llama `on_open`).
7. **B13**: queda una ventana de carrera entre "¿corre?" y el `claim_cron_job`
   de `run_job_now`; si se pierde, el intento cuenta (como antes). Documentado
   en el código.
8. **B14**: el `send_newsletter.py` corrido a mano sin `--publication` sigue
   usando el ledger por archivo (compatibilidad).

## No hecho

Nada de la lista quedó sin hacer. Tanda 2 y lo marcado fuera de alcance (DST en
cron, throttle/enumeración del login, consolidación, `min_items` de
`publish_issue`) no se tocó.

## Hallazgos nuevos

Nada significativo más allá de las decisiones de arriba. Los puntos 4–6 de
"Hallazgos nuevos" de `07-fixes.md` (MCP `content[0]`, cadena de delegación
`thread_local`, `bounded_fetch`) siguen abiertos.
