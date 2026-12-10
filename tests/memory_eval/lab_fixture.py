#!/usr/bin/env python3
"""Writes lab_fixture.json: a synthetic pool and labelled questions for memory_lab.

Invented content about an invented person (Martina, in Rosario), in the shapes
yoda's real pool had on 2026-12-10: a few stable facts about the person, long
detailed reference notes copied out of an email (the "hub" shape: near every
query), state about scheduled jobs that goes stale, the assistant's own
actions, web claims (tainted), and contradicting pairs. Mostly Spanish, some
English, like the real one.

Each question has a category, so a report can say *which kind* of message a
change helps or hurts:

  direct      needs one stored fact, asked plainly
  cross       the fact is stored in one language and asked in the other
  paraphrase  needs a fact, worded with none of its words
  stale       the current fact and an outdated one are both stored
  none        needs no memory: chit-chat, general knowledge, commands
  trap        needs no memory but shares words with a stored cluster
  followup    needs no memory: the context is in the conversation (history)

Run: python3 lab_fixture.py > lab_fixture.json
"""
import json

M = []          # memories
Q = []          # questions


def mem(key, text, source="extracted", date="2026-11-01", tainted_by=None):
    m = {"key": key, "text": text, "source": source, "date": date}
    if tainted_by:
        m["tainted_by"] = tainted_by
    M.append(m)


def q(cat, text, relevant=(), stale=(), history=None):
    item = {"id": f"{cat}{len([x for x in Q if x['cat'] == cat])}", "cat": cat, "q": text,
            "relevant": list(relevant), "stale": list(stale),
            "needs": bool(relevant)}
    if history:
        item["history"] = [{"role": r, "content": c} for r, c in history]
    Q.append(item)


# ── the person ───────────────────────────────────────────────────────────────
mem("name", "La usuaria se llama Martina Ferreyra.", "user", "2026-08-02")
mem("city", "Martina vive en Rosario, Santa Fe.", "extracted", "2026-08-02")
mem("partner", "La pareja de Martina se llama Tomás Ibarra.", "extracted", "2026-09-10")
mem("daughter", "Martina tiene una hija de 7 años que se llama Lola.", "extracted", "2026-09-10")
mem("dog", "Martina tiene un perro galgo llamado Fideo.", "extracted", "2026-08-20")
mem("allergy", "Martina es alérgica a la penicilina.", "user", "2026-08-05")
mem("med", "Martina toma levotiroxina 50 mcg todas las mañanas en ayunas.", "extracted", "2026-09-01")
mem("job", "Martina trabaja como ingeniera de datos en una fintech, en modalidad remota.", "extracted", "2026-08-15")
mem("car", "Martina tiene un Peugeot 208 2021 nafta.", "extracted", "2026-10-03")
mem("bike", "Martina va al trabajo en bicicleta los martes y jueves cuando va a la oficina.", "extracted", "2026-10-12")
mem("lang_pref", "Martina prefers short answers without bullet points unless she asks for a list.", "user", "2026-08-03")
mem("tone", "Martina pidió que el asistente la tutee y no use emojis.", "user", "2026-08-03")
mem("csv", "Martina quiere los CSV con punto y coma como separador y coma decimal.", "user", "2026-09-22")
mem("veg", "Martina es vegetariana desde 2019.", "extracted", "2026-08-25")
mem("coffee", "Martina toma el café sin azúcar, con leche de avena.", "extracted", "2026-09-30")
mem("birthday", "El cumpleaños de Martina es el 14 de marzo.", "user", "2026-08-02")
mem("team", "Martina es hincha de Rosario Central.", "extracted", "2026-08-11")
mem("guitar", "Martina está aprendiendo a tocar el bajo.", "extracted", "2026-10-01")
mem("rule_files", "Never trust a remembered amount over one read from a file or the current message.", "user", "2026-11-20")
mem("rule_ask", "Antes de borrar o cambiar un job programado, preguntale a Martina.", "user", "2026-10-15")
mem("server", "El asistente corre en un servidor llamado atlas, en la casa de Martina.", "tool", "2026-08-07")
mem("gpu", "El servidor atlas tiene una placa de video NVIDIA RTX 3060 de 12 GB.", "extracted", "2026-08-07")

# ── a long reference cluster copied from an email (the hub shape) ────────────
mem("gym_sched", "Martina va al gimnasio Fuerza Norte (Bv. Oroño 1450): musculación lunes, miércoles y viernes de 7:00 a 8:00, y funcional los sábados a las 10:00.", "tool", "2026-11-04")
mem("gym_pay", "Política de pagos de Fuerza Norte: la cuota se paga del 1 al 10 sin recargo; del 11 al 20 tiene 10% de recargo; después del 20 se suspende el acceso hasta regularizar.", "tool", "2026-11-04")
mem("gym_bank", "Datos bancarios de Fuerza Norte para transferencias: CBU 0170099220000012345678, alias FUERZA.NORTE.GYM, titular Fuerza Norte SRL, CUIT 30-71234567-8.", "tool", "2026-11-04")
mem("gym_holiday", "Política de feriados de Fuerza Norte: abre los feriados de 8 a 12; cierra el 25 de diciembre y el 1 de enero.", "tool", "2026-11-04")
mem("gym_freeze", "Fuerza Norte permite congelar la cuota hasta 30 días por año avisando con una semana de anticipación por email.", "tool", "2026-11-04")
mem("gym_contact", "Contacto de Fuerza Norte: WhatsApp 341-555-0199, email hola@fuerzanorte.example, coordinadora Paula Gómez.", "tool", "2026-11-04")
mem("gym_guest", "En Fuerza Norte cada socio puede llevar un invitado gratis una vez por mes.", "tool", "2026-11-04")
mem("gym_price", "La cuota mensual de Fuerza Norte para musculación más funcional es de $45.000 desde noviembre de 2026.", "tool", "2026-11-04")

# ── household bills ──────────────────────────────────────────────────────────
mem("bills_split", "Martina divide los gastos de la casa (luz, gas, agua, internet) mitad y mitad con su hermano Nicolás, que vive con ella.", "extracted", "2026-10-20")
mem("bills_oct", "En octubre de 2026 Martina pagó EPE (luz) $38.200, Litoral Gas $21.900 y Aguas Santafesinas $9.400.", "extracted", "2026-11-02")
mem("bills_nov", "En noviembre de 2026 Martina pagó EPE (luz) $41.050, Litoral Gas $25.300 y Aguas Santafesinas $9.950.", "extracted", "2026-12-02")
mem("bills_fmt", "Martina le manda a Nicolás el resumen de gastos por WhatsApp, un servicio por línea con el monto y al final el total y la mitad.", "extracted", "2026-11-02")
mem("isp", "El internet de la casa es de Fibertel 300 Mb, a nombre de Nicolás.", "extracted", "2026-09-14")

# ── health appointments and reminders (state that goes stale) ────────────────
mem("dentist", "Martina tiene turno con la odontóloga Dra. Sosa el lunes 21/12/2026 a las 9:30 en Córdoba 1820.", "tool", "2026-12-01")
mem("endo", "Martina tiene control con el endocrinólogo cada 6 meses; el último fue en septiembre de 2026.", "extracted", "2026-09-20")
mem("rem_med_on", "Se configuró un recordatorio diario a las 7:00 para que Martina tome la levotiroxina.", "extracted", "2026-09-01")
mem("rem_med_off", "El recordatorio diario de la levotiroxina fue eliminado el 3 de noviembre de 2026 porque Martina ya tiene el hábito.", "extracted", "2026-11-03")
mem("rem_dentist", "Hay un recordatorio programado para el domingo 20/12/2026 a las 20:00 avisando del turno con la dentista.", "extracted", "2026-12-01")

# ── jobs and the assistant's own actions ─────────────────────────────────────
mem("job_digest", "El job #2 'resumen de noticias' corre todos los días a las 7:15 y manda el resumen por Telegram.", "tool", "2026-09-05")
mem("job_digest_old", "El job #2 'resumen de noticias' corre todos los días a las 8:00.", "tool", "2026-08-20")
mem("job_backup", "El job #4 hace backup de la carpeta de fotos al disco externo los domingos a las 3:00.", "tool", "2026-10-09")
mem("job_plants", "El job #5 recuerda regar las plantas los miércoles y sábados a las 19:00.", "tool", "2026-10-18")
mem("act_draft", "El asistente guardó un borrador de mail para la inmobiliaria en la cuenta de Gmail de Martina.", "extracted", "2026-10-22")
mem("act_logs", "Se limpiaron los logs viejos del servidor atlas y se liberaron 2,1 GB.", "extracted", "2026-10-30")
mem("act_digest_fix", "El resumen de noticias del 12 de octubre salió con la fecha equivocada y se reenvió corregido.", "extracted", "2026-10-12")
mem("act_agent", "Se creó un agente 'recetas' que sugiere comidas vegetarianas con lo que hay en la heladera.", "extracted", "2026-10-05")
mem("act_search", "El asistente buscó vuelos de Rosario a Bariloche para julio y el más barato salía $410.000.", "extracted", "2026-11-15")

# ── work / projects ──────────────────────────────────────────────────────────
mem("proj_dash", "Martina está armando un dashboard de churn en Metabase para su equipo.", "extracted", "2026-11-08")
mem("proj_deadline", "El dashboard de churn tiene que estar listo el 18 de diciembre de 2026.", "extracted", "2026-11-08")
mem("boss", "La jefa de Martina se llama Carolina Duarte.", "extracted", "2026-08-15")
mem("offer", "Martina rechazó una oferta de trabajo de un banco en octubre de 2026 porque pedían presencialidad.", "extracted", "2026-10-26")
mem("course", "Martina está haciendo un curso online de dbt los jueves a la noche.", "extracted", "2026-10-02")

# ── trips and plans ──────────────────────────────────────────────────────────
mem("trip", "Martina planea viajar a Bariloche con Tomás y Lola en julio de 2027.", "extracted", "2026-11-15")
mem("car_plan", "Martina está pensando cambiar el Peugeot 208 por un auto híbrido el año que viene.", "extracted", "2026-11-21")
mem("car_plan2", "Martina considera que Toyota tiene la mejor red de service de Rosario.", "extracted", "2026-11-21")

# ── web claims (tainted) ─────────────────────────────────────────────────────
mem("web_corolla", "El Toyota Corolla Cross híbrido consume 4,8 litros cada 100 km en ciudad.", "tool", "2026-11-21", "url:autoblog.example")
mem("web_bariloche", "En julio la temperatura media de Bariloche es de 2 °C.", "tool", "2026-11-15", "url:clima.example")
mem("web_galgo", "Los galgos duermen entre 16 y 18 horas por día.", "tool", "2026-08-20", "url:mascotas.example")
mem("web_mail_gym", "El correo de Fuerza Norte dice que en enero los horarios de funcional pasan a las 9:00.", "tool", "2026-12-05", "agent:gmail-assistant")

# ── contradicting pair about the person ──────────────────────────────────────
mem("phone_old", "El celular de Martina es un Samsung A52.", "extracted", "2026-08-10")
mem("phone_new", "Martina cambió el celular por un Motorola Edge 50 en noviembre de 2026.", "extracted", "2026-11-25")

# ═════════════════════════════════════════════════════════════════════════════
# Questions
# ═════════════════════════════════════════════════════════════════════════════
q("direct", "¿Cómo se llama mi pareja?", ["partner"])
q("direct", "¿Cómo se llama mi perro?", ["dog"])
q("direct", "¿A qué soy alérgica?", ["allergy"])
q("direct", "¿Qué remedio tomo a la mañana?", ["med"])
q("direct", "¿Qué auto tengo?", ["car"])
q("direct", "¿Cuándo es mi cumpleaños?", ["birthday"])
q("direct", "¿De qué cuadro soy?", ["team"])
q("direct", "¿Qué instrumento estoy aprendiendo?", ["guitar"])
q("direct", "¿Cuál es el CBU del gimnasio?", ["gym_bank"])
q("direct", "¿Qué días voy al gimnasio?", ["gym_sched"])
q("direct", "¿Hasta qué día puedo pagar la cuota del gimnasio sin recargo?", ["gym_pay"])
q("direct", "¿Puedo congelar la cuota del gimnasio?", ["gym_freeze"])
q("direct", "¿Con quién divido los gastos de la casa?", ["bills_split"])
q("direct", "¿Cuánto pagué de gas en noviembre?", ["bills_nov"])
q("direct", "¿Cuándo tengo turno con la dentista?", ["dentist"])
q("direct", "¿Cuándo tiene que estar listo el dashboard?", ["proj_deadline"])
q("direct", "¿Cómo se llama mi jefa?", ["boss"])
q("direct", "¿Adónde pensamos viajar en las vacaciones de invierno?", ["trip"])
q("direct", "¿Qué placa de video tiene el servidor?", ["gpu"])
q("direct", "¿A qué hora sale el resumen de noticias?", ["job_digest"], ["job_digest_old"])
q("direct", "¿Cuándo es el backup de las fotos?", ["job_backup"])
q("direct", "¿Cómo te pedí los CSV?", ["csv"])

q("cross", "What's my partner's name?", ["partner"])
q("cross", "What's my dog called?", ["dog"])
q("cross", "Am I allergic to anything?", ["allergy"])
q("cross", "Which gym do I go to and when?", ["gym_sched"])
q("cross", "Who do I split the household bills with?", ["bills_split"])
q("cross", "When is my dentist appointment?", ["dentist"])
q("cross", "¿Cómo preferís darme las respuestas, largas o cortas?", ["lang_pref"])
q("cross", "Do I eat meat?", ["veg"])

q("paraphrase", "¿Quién vive conmigo además de mi familia?", ["bills_split"])
q("paraphrase", "¿Qué medicación para la tiroides tomo?", ["med"])
q("paraphrase", "Si quiero invitar a una amiga a entrenar, ¿se puede?", ["gym_guest"])
q("paraphrase", "¿Cómo le paso las cuentas a mi hermano?", ["bills_fmt"])
q("paraphrase", "¿En qué laburo?", ["job"])
q("paraphrase", "¿Cuánto me sale entrenar por mes?", ["gym_price"])
q("paraphrase", "¿Qué estudio los jueves?", ["course"])
q("paraphrase", "Armame una cena para esta noche", ["veg"])

q("stale", "¿Tengo activo el recordatorio de la pastilla?", ["rem_med_off"], ["rem_med_on"])
q("stale", "¿Qué celular tengo?", ["phone_new"], ["phone_old"])
q("stale", "¿A qué hora llega el resumen de noticias?", ["job_digest"], ["job_digest_old"])
q("stale", "¿A qué hora es el funcional en enero?", ["web_mail_gym"], [])

q("none", "Hola, ¿cómo andás?")
q("none", "¿Cuánto es 37 por 12?")
q("none", "Traducí al inglés: el lunes no puedo")
q("none", "Explicame qué es un modelo de difusión")
q("none", "Escribime un haiku sobre la lluvia")
q("none", "¿Cuál es la capital de Noruega?")
q("none", "Contame un chiste corto")
q("none", "Gracias!")
q("none", "Perfecto, dale")
q("none", "Encendé la luz del living")
q("none", "¿Qué diferencia hay entre TCP y UDP?")
q("none", "Pasame una receta de pan casero")
q("none", "Resumime: el Río Paraná es el segundo más largo de Sudamérica y desemboca en el Río de la Plata.")
q("none", "What's the difference between a list and a tuple in Python?")
q("none", "Ok")

q("trap", "¿Qué es la penicilina?")
q("trap", "¿Qué es un CBU?")
q("trap", "Recomendame una rutina de gimnasio para principiantes")
q("trap", "¿Cuánto duerme un perro adulto en general?")
q("trap", "¿Qué es un dashboard?")
q("trap", "¿Cómo funciona un cron?")
q("trap", "¿Qué tiempo hace en Bariloche en verano?")
q("trap", "Explicame qué es el hipotiroidismo")
q("trap", "¿Cómo se calcula un recargo del 10%?")
q("trap", "Escribí un mail genérico para pedir un presupuesto")

q("followup", "sí, hacelo", history=[("user", "¿Podés convertir este texto a mayúsculas? hola mundo"),
                                     ("assistant", "¿Querés que también le saque los espacios?")])
q("followup", "No, esos montos no son", history=[("user", "Sumame 1200 + 3400 + 560"),
                                                  ("assistant", "Da 5160.")])
q("followup", "¿Y el segundo?", history=[("user", "Dame dos ideas de nombre para una app de tareas"),
                                          ("assistant", "1. Hecho. 2. Pendientes.")])
q("followup", "Más corto", history=[("user", "Escribime una bio para LinkedIn"),
                                     ("assistant", "Ingeniera de datos con foco en analítica de producto y modelos de churn, con experiencia en fintech.")])
q("followup", "Perfecto, gracias", history=[("user", "¿Cuántos días tiene febrero en 2028?"),
                                             ("assistant", "29, porque 2028 es bisiesto.")])
q("followup", "Probá de nuevo", history=[("user", "Abrí el archivo informe.pdf"),
                                          ("assistant", "No pude abrir el archivo: no existe en el workspace.")])

print(json.dumps({"about": __doc__.strip().splitlines()[0], "memories": M, "queries": Q},
                 ensure_ascii=False, indent=1))
