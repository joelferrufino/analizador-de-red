"""
Analizador de Red Eléctrica - Dashboard (Flet)

Flujo: ESP32 -> Mosquitto (MQTT) -> Node-RED -> WebSocket -> este dashboard.

Uso normal:      python analizador.py
Modo demo:       python analizador.py --demo     (datos simulados, sin ESP32 ni Node-RED)

El ESP32 manda un JSON por segundo con: voltaje (V), corriente (A) y potencia.
La potencia es V x I, o sea potencia APARENTE: por eso se muestra en VA y no en W.
"""
import asyncio
import json
import math
import os
import queue
import random
import sys
import threading
import time
from collections import deque
from datetime import datetime

import flet as ft
import websocket  # paquete: websocket-client

# ----------------------------------------------------------------------------
# Configuración
# ----------------------------------------------------------------------------
WS_URL = os.environ.get("WS_URL", "ws://localhost:1880/ws/analizador")
MQTT_TOPIC = "analizador/mediciones"
DEMO = "--demo" in sys.argv

HIST = 60            # cantidad de muestras en el gráfico (1 por segundo = 1 minuto)
STALE_S = 3.0        # segundos sin datos para considerar que el ESP32 dejó de mandar

# Umbrales (ajustalos a gusto)
V_OK_MIN, V_OK_MAX = 198.0, 242.0     # 220 V  -10% / +10%
I_MAX, I_ALTA = 20.0, 16.0            # ACS712 de 20 A
S_MAX = 4400.0                        # 220 V x 20 A

# Paleta: grises neutros + un solo color de acento. Los colores de estado
# (verde / ámbar / rojo) se usan solo en el puntito de estado, no en todo.
BG = "#141414"
PANEL = "#1C1C1C"
LINEA = "#2C2C2C"
TEXTO = "#EDEDED"
SUAVE = "#8F8F8F"
TENUE = "#555555"
ACENTO = "#E2A23B"
OK = "#8CBF7A"
AVISO = "#E2A23B"
MAL = "#E0675A"

NIVELES = {"ok": OK, "warn": AVISO, "bad": MAL, "off": TENUE}
FUENTE_NUM = "Consolas"   # números de ancho fijo: no "bailan" al cambiar


# ----------------------------------------------------------------------------
# Helpers
# ----------------------------------------------------------------------------
def borde(grosor, color):
    if hasattr(ft, "Border"):
        return ft.Border.all(grosor, color)
    return ft.border.all(grosor, color)


def borde_abajo(grosor, color):
    lado = ft.BorderSide(grosor, color)
    if hasattr(ft, "Border"):
        return ft.Border(bottom=lado)
    return ft.border.only(bottom=lado)


def borde_izq(grosor, color):
    lado = ft.BorderSide(grosor, color)
    if hasattr(ft, "Border"):
        return ft.Border(left=lado)
    return ft.border.only(left=lado)


def pad(h=0, v=0):
    if hasattr(ft, "Padding"):
        return ft.Padding(left=h, right=h, top=v, bottom=v)
    return ft.padding.symmetric(horizontal=h, vertical=v)


def fmt(valor, decimales):
    return "--" if valor is None else f"{float(valor):.{decimales}f}"


def a_float(x):
    try:
        v = float(x)
        return None if math.isnan(v) else v
    except (TypeError, ValueError):
        return None


def clamp01(x):
    return max(0.0, min(1.0, x))


def tiempo_hms(seg):
    seg = int(seg)
    return f"{seg // 3600:02d}:{(seg % 3600) // 60:02d}:{seg % 60:02d}"


def energia_txt(vah):
    return f"{vah / 1000:.3f} kVAh" if vah >= 1000 else f"{vah:.2f} VAh"


# ----------------------------------------------------------------------------
# Evaluación de estados: devuelven (texto, nivel)
# ----------------------------------------------------------------------------
def estado_tension(v):
    if v is None:
        return "sin datos", "off"
    if v < 20:
        return "sin tensión", "off"
    if v < V_OK_MIN:
        return "baja", "bad"
    if v > V_OK_MAX:
        return "alta", "bad"
    return "normal", "ok"


def estado_corriente(i):
    if i is None:
        return "sin datos", "off"
    if i < 0.05:
        return "sin carga", "off"
    if i >= I_MAX * 0.95:
        return "sobrecarga", "bad"
    if i >= I_ALTA:
        return "alta", "warn"
    return "normal", "ok"


def estado_potencia(s):
    if s is None:
        return "sin datos", "off"
    if s < 1:
        return "sin carga", "off"
    if s >= S_MAX * 0.9:
        return "muy alta", "bad"
    if s >= S_MAX * 0.7:
        return "alta", "warn"
    return "normal", "ok"


# ----------------------------------------------------------------------------
# Componentes visuales
# ----------------------------------------------------------------------------
def etiqueta(texto):
    return ft.Text(texto, size=12, color=SUAVE)


def panel(content, col=None, padding=20):
    return ft.Container(
        content=content,
        bgcolor=PANEL,
        border=borde(1, LINEA),
        border_radius=6,
        padding=padding,
        col=col,
    )


def lectura(titulo, unidad):
    """Panel de una medición: valor grande, estado y mín/máx/promedio."""
    valor = ft.Text("--", size=44, weight=ft.FontWeight.W_500, color=TEXTO,
                    font_family=FUENTE_NUM)
    punto = ft.Container(width=8, height=8, border_radius=4, bgcolor=TENUE)
    estado = ft.Text("sin datos", size=12, color=SUAVE)
    stats = ft.Text("mín --  máx --  prom --", size=12, color=TENUE,
                    font_family=FUENTE_NUM)
    card = panel(
        ft.Column(
            [
                etiqueta(titulo),
                ft.Row(
                    [valor, ft.Text(unidad, size=18, color=SUAVE)],
                    vertical_alignment=ft.CrossAxisAlignment.END,
                    spacing=6,
                ),
                ft.Row([punto, estado], spacing=8,
                       vertical_alignment=ft.CrossAxisAlignment.CENTER),
                ft.Container(height=1, bgcolor=LINEA),
                stats,
            ],
            spacing=10,
        ),
        col={"xs": 12, "md": 4},
    )
    return {"card": card, "valor": valor, "punto": punto, "estado": estado, "stats": stats}


def fila(texto, control):
    return ft.Row(
        [etiqueta(texto), control],
        alignment=ft.MainAxisAlignment.SPACE_BETWEEN,
    )


def dato(texto="--"):
    return ft.Text(texto, size=13, color=TEXTO, font_family=FUENTE_NUM)


# ----------------------------------------------------------------------------
# Aplicación
# ----------------------------------------------------------------------------
def main(page: ft.Page):
    page.title = "Analizador de Red"
    page.theme_mode = ft.ThemeMode.DARK
    page.bgcolor = BG
    page.padding = 28
    page.scroll = ft.ScrollMode.AUTO
    try:
        page.window.width = 1100
        page.window.height = 820
        page.window.min_width = 720
        page.window.min_height = 600
    except Exception:
        pass

    # ---------------- estado ----------------
    metas = {
        "voltaje":   {"label": "Tensión",   "unidad": "V",  "dec": 1, "escala": 260.0},
        "corriente": {"label": "Corriente", "unidad": "A",  "dec": 2, "escala": 5.0},
        "potencia":  {"label": "Potencia",  "unidad": "VA", "dec": 1, "escala": 1000.0},
    }
    hist = {k: deque(maxlen=HIST) for k in metas}
    stats = {k: {"min": None, "max": None, "sum": 0.0, "n": 0} for k in metas}
    sesion = {
        "inicio": time.time(), "energia_vah": 0.0, "pico_va": 0.0, "muestras": 0,
        "ultimo_t": None, "intervalo": None, "ultimo": {},
    }
    conexion = {"ws": False}
    sel = {"k": "voltaje"}

    # ---------------- encabezado ----------------
    estado_punto = ft.Container(width=8, height=8, border_radius=4, bgcolor=AVISO)
    estado_txt = ft.Text("Conectando...", size=13, color=TEXTO)
    reloj_txt = ft.Text("", size=13, color=SUAVE, font_family=FUENTE_NUM)

    encabezado = ft.Row(
        [
            ft.Column(
                [
                    ft.Text("Analizador de red", size=22, weight=ft.FontWeight.W_600,
                            color=TEXTO),
                    ft.Text("ESP32 · tablero eléctrico", size=12, color=SUAVE),
                ],
                spacing=2,
            ),
            ft.Row(
                [ft.Row([estado_punto, estado_txt], spacing=8,
                        vertical_alignment=ft.CrossAxisAlignment.CENTER),
                 ft.Container(width=1, height=16, bgcolor=LINEA),
                 reloj_txt],
                spacing=16,
                vertical_alignment=ft.CrossAxisAlignment.CENTER,
            ),
        ],
        alignment=ft.MainAxisAlignment.SPACE_BETWEEN,
        vertical_alignment=ft.CrossAxisAlignment.CENTER,
    )

    def poner_estado(texto, color):
        estado_txt.value = texto
        estado_punto.bgcolor = color

    # ---------------- aviso (solo aparece si algo está fuera de rango) ----------------
    aviso_txt = ft.Text("", size=13, color=TEXTO)
    aviso = ft.Container(
        content=aviso_txt,
        border=borde_izq(3, MAL),
        bgcolor=PANEL,
        padding=pad(14, 10),
        visible=False,
    )

    # ---------------- lecturas ----------------
    l_v = lectura("Tensión", "V")
    l_i = lectura("Corriente", "A")
    l_p = lectura("Potencia aparente", "VA")
    por_clave = {"voltaje": l_v, "corriente": l_i, "potencia": l_p}

    # ---------------- historial (barras en vivo) ----------------
    ALTO_GRAF = 160
    barras = [
        ft.Container(expand=True, height=2, bgcolor=LINEA, border_radius=1)
        for _ in range(HIST)
    ]
    graf_fila = ft.Row(barras, spacing=2, height=ALTO_GRAF,
                       vertical_alignment=ft.CrossAxisAlignment.END)
    graf_escala = ft.Text("", size=12, color=TENUE, font_family=FUENTE_NUM)
    graf_actual = ft.Text("--", size=13, color=TEXTO, font_family=FUENTE_NUM)
    pestanias = {}

    def estilo_pestanias():
        for k, (cont, txt) in pestanias.items():
            activo = k == sel["k"]
            txt.color = TEXTO if activo else SUAVE
            cont.border = borde_abajo(2, ACENTO if activo else "transparent")

    def seleccionar(k):
        sel["k"] = k
        estilo_pestanias()
        pintar_grafico()
        try:
            page.update()
        except Exception:
            pass

    for k, meta in metas.items():
        t = ft.Text(meta["label"], size=13, color=SUAVE)
        c = ft.Container(content=t, padding=pad(2, 6),
                         on_click=lambda e, k=k: seleccionar(k))
        pestanias[k] = (c, t)

    def pintar_grafico():
        k = sel["k"]
        meta = metas[k]
        datos = list(hist[k])
        ymax = max(max(datos, default=0) * 1.2, meta["escala"])
        n = len(datos)
        for idx, barra in enumerate(barras):
            j = idx - (HIST - n)
            if j < 0:
                barra.height = 2
                barra.bgcolor = LINEA
            else:
                barra.height = max(2, clamp01(datos[j] / ymax) * ALTO_GRAF)
                barra.bgcolor = ACENTO if j == n - 1 else "#6B5530"
        graf_escala.value = f"último minuto · escala 0–{ymax:.0f} {meta['unidad']}"
        graf_actual.value = (
            f"{datos[-1]:.{meta['dec']}f} {meta['unidad']}" if datos else "--"
        )

    panel_grafico = panel(
        ft.Column(
            [
                ft.Row(
                    [etiqueta("Historial"),
                     ft.Row([c for c, _ in pestanias.values()], spacing=18)],
                    alignment=ft.MainAxisAlignment.SPACE_BETWEEN,
                ),
                graf_fila,
                ft.Row([graf_escala, graf_actual],
                       alignment=ft.MainAxisAlignment.SPACE_BETWEEN),
            ],
            spacing=16,
        ),
        col=12,
    )

    # ---------------- sesión ----------------
    energia_c = ft.Text("0.00 VAh", size=28, weight=ft.FontWeight.W_500, color=TEXTO,
                        font_family=FUENTE_NUM)
    pico_c = dato("0 VA")
    tiempo_c = dato("00:00:00")
    muestras_c = dato("0")

    def reiniciar(e=None):
        for k in metas:
            hist[k].clear()
            stats[k].update({"min": None, "max": None, "sum": 0.0, "n": 0})
        sesion.update({"inicio": time.time(), "energia_vah": 0.0, "pico_va": 0.0,
                       "muestras": 0})
        refrescar()
        page.update()

    boton_reset = ft.Container(
        content=ft.Text("Reiniciar sesión", size=12, color=SUAVE),
        border=borde(1, LINEA), border_radius=4, padding=pad(12, 7),
        on_click=reiniciar, ink=True,
    )

    panel_sesion = panel(
        ft.Column(
            [
                ft.Row([etiqueta("Energía de la sesión"), boton_reset],
                       alignment=ft.MainAxisAlignment.SPACE_BETWEEN),
                energia_c,
                ft.Container(height=1, bgcolor=LINEA),
                fila("Pico de potencia", pico_c),
                fila("Duración", tiempo_c),
                fila("Muestras recibidas", muestras_c),
            ],
            spacing=12,
        ),
        col={"xs": 12, "md": 6},
    )

    # ---------------- conexión ----------------
    fuente_c = dato("demo (simulado)" if DEMO else "WebSocket · Node-RED")
    topico_c = dato(MQTT_TOPIC)
    ultimo_c = dato()
    frecuencia_c = dato()

    panel_conexion = panel(
        ft.Column(
            [
                etiqueta("Conexión"),
                ft.Container(height=1, bgcolor=LINEA),
                fila("Fuente", fuente_c),
                fila("Tópico MQTT", topico_c),
                fila("Último dato", ultimo_c),
                fila("Frecuencia", frecuencia_c),
            ],
            spacing=12,
        ),
        col={"xs": 12, "md": 6},
    )

    # ---------------- armado de la página ----------------
    page.spacing = 16
    page.add(
        encabezado,
        ft.Container(height=1, bgcolor=LINEA),
        aviso,
        ft.ResponsiveRow([l_v["card"], l_i["card"], l_p["card"]],
                         spacing=16, run_spacing=16),
        ft.ResponsiveRow([panel_grafico], spacing=16, run_spacing=16),
        ft.ResponsiveRow([panel_sesion, panel_conexion], spacing=16, run_spacing=16),
    )

    # ---------------- refresco de la pantalla ----------------
    def refrescar():
        u = sesion["ultimo"]
        v, i, p = u.get("voltaje"), u.get("corriente"), u.get("potencia")
        estados = {
            "voltaje": estado_tension(v),
            "corriente": estado_corriente(i),
            "potencia": estado_potencia(p),
        }
        valores = {"voltaje": v, "corriente": i, "potencia": p}

        for k, l in por_clave.items():
            meta = metas[k]
            texto, nivel = estados[k]
            l["valor"].value = fmt(valores[k], meta["dec"])
            l["estado"].value = texto
            l["punto"].bgcolor = NIVELES[nivel]
            s = stats[k]
            if s["n"]:
                d = meta["dec"]
                l["stats"].value = (f"mín {s['min']:.{d}f}  máx {s['max']:.{d}f}  "
                                    f"prom {s['sum'] / s['n']:.{d}f}")
            else:
                l["stats"].value = "mín --  máx --  prom --"

        # aviso solo para lo importante
        alertas = []
        if v is not None and v >= 20 and not (V_OK_MIN <= v <= V_OK_MAX):
            alertas.append(f"Tensión fuera de rango: {v:.1f} V")
        if i is not None and i >= I_ALTA:
            alertas.append(f"Corriente alta: {i:.2f} A")
        aviso.visible = bool(alertas)
        aviso_txt.value = "   ·   ".join(alertas)

        energia_c.value = energia_txt(sesion["energia_vah"])
        pico_c.value = f"{sesion['pico_va']:.0f} VA"
        muestras_c.value = str(sesion["muestras"])

        pintar_grafico()

    def procesar(ahora, datos):
        if sesion["ultimo_t"]:
            dt = ahora - sesion["ultimo_t"]
            sesion["intervalo"] = dt
            # energía = potencia x tiempo (se ignoran huecos largos sin datos)
            p_prev = sesion["ultimo"].get("potencia")
            if p_prev is not None and dt < 5:
                sesion["energia_vah"] += p_prev * dt / 3600.0
        sesion["ultimo_t"] = ahora
        sesion["muestras"] += 1

        sesion["ultimo"] = {k: a_float(datos.get(k)) for k in metas}
        for k in metas:
            val = sesion["ultimo"][k]
            if val is None:
                continue
            hist[k].append(val)
            s = stats[k]
            s["min"] = val if s["min"] is None else min(s["min"], val)
            s["max"] = val if s["max"] is None else max(s["max"], val)
            s["sum"] += val
            s["n"] += 1
        p = sesion["ultimo"]["potencia"]
        if p is not None:
            sesion["pico_va"] = max(sesion["pico_va"], p)

    # ---------------- WebSocket / demo ----------------
    # Los datos llegan en un hilo aparte (WebSocket o simulador). Ese hilo NO
    # toca la pantalla: solo deja cada mensaje en esta cola, junto con la hora
    # de llegada. La pantalla la actualiza un bucle que corre dentro de Flet
    # (ver actualizar_pantalla). Si un hilo aparte llama a page.update(), Flet
    # 1.x no siempre redibuja hasta que pasa algo en la ventana (un clic,
    # cambiar de pestaña...), que era justo el problema.
    cola = queue.Queue()

    def on_message(ws, mensaje):
        try:
            datos = json.loads(mensaje)
        except json.JSONDecodeError:
            return
        if isinstance(datos, dict):
            cola.put((time.time(), datos))

    def on_open(ws):
        conexion["ws"] = True

    def on_close(ws, *args):
        conexion["ws"] = False

    def escuchar():
        # Reintenta solo si Node-RED se cae o todavía no arrancó
        while True:
            ws = websocket.WebSocketApp(
                WS_URL, on_open=on_open, on_message=on_message, on_close=on_close
            )
            ws.run_forever(ping_interval=20, ping_timeout=10)
            conexion["ws"] = False
            time.sleep(3)

    def simular():
        t0 = time.time()
        while True:
            x = time.time() - t0
            v = 220 + 4 * math.sin(x / 6) + random.uniform(-0.8, 0.8)
            carga = 0.5 + 0.45 * math.sin(x / 9) + (6 if (x % 40) > 30 else 0)
            i = max(0.0, carga + random.uniform(-0.05, 0.05))
            cola.put((time.time(), {
                "voltaje": round(v, 1),
                "corriente": round(i, 2),
                "potencia": round(v * i, 1),
            }))
            time.sleep(1.0)   # igual que el ESP32: un dato por segundo

    async def actualizar_pantalla():
        while True:
            # 1) procesa todo lo que llegó desde la última vuelta
            hubo_datos = False
            while not cola.empty():
                t_llegada, datos = cola.get_nowait()
                procesar(t_llegada, datos)
                hubo_datos = True
            if hubo_datos:
                refrescar()

            # 2) reloj, tiempos y estado de la conexión
            ahora = time.time()
            reloj_txt.value = datetime.now().strftime("%d/%m/%Y  %H:%M:%S")
            tiempo_c.value = tiempo_hms(ahora - sesion["inicio"])
            u = sesion["ultimo_t"]
            edad = None if u is None else ahora - u
            ultimo_c.value = "--" if edad is None else f"hace {edad:.1f} s"
            iv = sesion["intervalo"]
            frecuencia_c.value = "--" if not iv else f"{1 / iv:.1f} datos/s"

            if DEMO:
                poner_estado("Modo demo", ACENTO)
            elif not conexion["ws"]:
                poner_estado("Sin conexión con Node-RED", MAL)
            elif edad is None or edad > STALE_S:
                poner_estado("Esperando datos del ESP32", AVISO)
            else:
                poner_estado("En vivo", OK)

            # 3) un solo page.update() por vuelta, desde el bucle de Flet
            try:
                page.update()
            except Exception:
                pass
            await asyncio.sleep(0.25)

    estilo_pestanias()
    pintar_grafico()
    page.update()

    hilo_datos = simular if DEMO else escuchar
    threading.Thread(target=hilo_datos, daemon=True).start()
    page.run_task(actualizar_pantalla)


if __name__ == "__main__":
    if hasattr(ft, "run"):
        ft.run(main)
    else:
        ft.app(target=main)
