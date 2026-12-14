#!/usr/bin/env python3
"""Resumen de una carpeta de resultados de scripts/medir.sh.

Uso:  python3 scripts/analizar.py resultados/<carpeta>

Lee topologia.env, los CSV de Loom_bench y las salidas de perf, y escribe resumen.md en la
misma carpeta (y lo muestra). Solo usa la biblioteca estándar de Python.
"""

import csv
import re
import statistics
import sys
from pathlib import Path

ESCENARIOS = ["vacias", "trozos_128", "trozos_1024", "trozos_8192", "grandes", "desiguales", "recursivo", "frames"]

# Conjuntos de la fase capacidad, en el orden en que se muestran.
CONJUNTOS = [
    ("rapidos", "rápidos"),
    ("fisicos", "rápidos + lentos"),
    ("rapidos_smt", "rápidos con SMT"),
    ("todos", "todas"),
]

# Escenarios sin trabajo real: su «techo» no significa nada.
SIN_TECHO = {"vacias"}

VARIACION_ALTA = 10.0   # % entre rondas a partir del que no hay que fiarse
DISPERSION_ALTA = 25.0  # % (máx − mín) / mediana dentro de una medida


# ---- Lectura ----

def leer_env(ruta):
    datos = {}
    if ruta.exists():
        for linea in ruta.read_text(encoding="utf-8", errors="replace").splitlines():
            if "=" in linea:
                clave, valor = linea.split("=", 1)
                datos[clave.strip()] = valor.strip()
    return datos


def lista_cpus(texto):
    return [int(x) for x in (texto or "").split(",") if x.strip()]


def numero(texto):
    try:
        return float(texto)
    except (TypeError, ValueError):
        return None


def leer_banco(ruta):
    """Filas de un CSV de Loom_bench, o None si no existe o está vacío."""
    if not ruta.exists():
        return None
    with ruta.open(newline="", encoding="utf-8", errors="replace") as archivo:
        filas = list(csv.DictReader(archivo))
    return filas or None


def secuenciales(filas):
    return {f["escenario"]: numero(f["mediana_ms"]) for f in filas if f.get("backend") == "secuencial"}


def del_pool(filas):
    return [f for f in filas if f.get("backend") == "loom"]


# ---- Formato ----

def tabla(cabecera, filas):
    lineas = [
        "| " + " | ".join(cabecera) + " |",
        "|" + "|".join(":---" if i == 0 else "---:" for i in range(len(cabecera))) + "|",
    ]
    lineas += ["| " + " | ".join(fila) + " |" for fila in filas]
    return "\n".join(lineas)


def ordenar_escenarios(nombres):
    conocidos = [e for e in ESCENARIOS if e in nombres]
    return conocidos + sorted(set(nombres) - set(conocidos))


def interpolar(puntos, x):
    """Interpolación lineal; fuera del último punto, el último valor."""
    puntos = sorted(dict(puntos).items())
    if x <= puntos[0][0]:
        return puntos[0][1]
    for (x0, y0), (x1, y1) in zip(puntos, puntos[1:]):
        if x <= x1:
            return y0 + (y1 - y0) * (x - x0) / (x1 - x0)
    return puntos[-1][1]


# ---- Análisis ----

class Analisis:
    def __init__(self, carpeta):
        self.carpeta = carpeta
        self.topo = leer_env(carpeta / "topologia.env")
        self.n = int(self.topo.get("N", "0") or 0)
        self.rapidos = lista_cpus(self.topo.get("RAPIDOS"))
        self.lentos = lista_cpus(self.topo.get("LENTOS"))
        self.hermanos_r = lista_cpus(self.topo.get("HERMANOS_RAPIDOS"))
        self.avisos = []
        self.capacidad = self.leer_capacidad()
        self.rondas = self.leer_rondas()

    # -- Capacidad --

    def leer_capacidad(self):
        """Rendimiento de la CPU sin pool: trabajos por ms de una copia secuencial.

        t_solo: ms de una copia sola en un núcleo rápido (la mejor de las referencias medidas).
        conjuntos: por conjunto, el número de copias y la suma de 1/ms de todas las copias a la
        vez. Esa suma es el techo: lo más que puede rendir esa parte de la CPU.
        """
        d = self.carpeta / "capacidad"
        solos = [secuenciales(f) for f in (leer_banco(r) for r in sorted(d.glob("ref*.csv"))) if f]
        if not solos:
            return None
        t_ref = {}
        for escenario in set().union(*solos):
            tiempos = [s[escenario] for s in solos if s.get(escenario)]
            if tiempos and escenario not in SIN_TECHO:
                t_ref[escenario] = min(tiempos)
        resultado = {"t_ref": t_ref, "lento": None, "conjuntos": {}}

        lento = leer_banco(d / "lento_solo.csv")
        if lento:
            t = secuenciales(lento)
            resultado["lento"] = {e: t_ref[e] / t[e] for e in t_ref if t.get(e)}

        esperadas = {
            "rapidos": len(self.rapidos),
            "fisicos": len(self.rapidos) + len(self.lentos),
            "rapidos_smt": len(self.rapidos) + len(self.hermanos_r),
            "todos": self.n,
        }
        for nombre, _ in CONJUNTOS:
            sub = d / nombre
            if not sub.is_dir():
                continue
            copias = [secuenciales(f) for f in (leer_banco(a) for a in sorted(sub.glob("cpu*.csv"))) if f]
            if len(copias) != esperadas[nombre]:
                self.avisos.append(f"Capacidad «{nombre}»: hay {len(copias)} copias de {esperadas[nombre]}; "
                                   "ese techo sale más bajo de lo que es.")
            rendimientos = {}
            for escenario in t_ref:
                tiempos = [c.get(escenario) for c in copias]
                if tiempos and all(tiempos):
                    rendimientos[escenario] = sum(1 / t for t in tiempos)
            resultado["conjuntos"][nombre] = (len(copias), rendimientos)
        return resultado

    def techo(self, fase, escenario, hilos):
        """Rendimiento máximo (trabajos por ms) de las CPUs que usa la fase con esos hilos."""
        if not self.capacidad or escenario in SIN_TECHO or escenario not in self.capacidad["t_ref"]:
            return None
        conjuntos = self.capacidad["conjuntos"]

        def capacidad(nombre):
            return conjuntos.get(nombre, (0, {}))[1].get(escenario)

        nr, nl, nhr = len(self.rapidos), len(self.lentos), len(self.hermanos_r)
        rapidos = capacidad("rapidos")
        if rapidos is None:
            return None
        puntos = [(0, 0.0), (1, 1 / self.capacidad["t_ref"][escenario]), (nr, rapidos)]
        if fase in ("homogeneo", "l3"):
            pass
        elif fase == "hibrido":
            if capacidad("fisicos"):
                puntos.append((nr + nl, capacidad("fisicos")))
        elif fase == "smt":
            con_smt = capacidad("rapidos_smt") if nl else capacidad("todos")
            if con_smt:
                puntos.append((nr + nhr, con_smt))
        elif fase in ("real", "carga"):
            # Supone el orden habitual de Linux: rápidos, después lentos y por último SMT.
            if nl and capacidad("fisicos"):
                puntos.append((nr + nl, capacidad("fisicos")))
            if capacidad("todos"):
                puntos.append((self.n, capacidad("todos")))
        else:
            return None
        return interpolar(puntos, hilos)

    # -- Fases del banco --

    def leer_rondas(self):
        rondas = []
        for ruta in sorted((self.carpeta / "real").glob("ronda*.csv")):
            filas = leer_banco(ruta)
            if filas:
                rondas.append(filas)
        return rondas

    def agrupar(self, conjunto_de_filas):
        """{(escenario, hilos): [filas del pool]} y {escenario: [ms secuencial]} de varias ejecuciones."""
        pool, secuencial = {}, {}
        for filas in conjunto_de_filas:
            for f in del_pool(filas):
                pool.setdefault((f["escenario"], int(f["hilos"])), []).append(f)
            for escenario, ms in secuenciales(filas).items():
                secuencial.setdefault(escenario, []).append(ms)
        return pool, secuencial

    def tabla_aceleracion(self, fase, conjunto_de_filas, comparar_con=None):
        pool, secuencial = self.agrupar(conjunto_de_filas)
        if not pool:
            return None
        hilos = sorted({h for _, h in pool})
        escenarios = ordenar_escenarios({e for e, _ in pool})
        filas = []
        for escenario in escenarios:
            ms = secuencial.get(escenario)
            fila = [escenario, f"{statistics.median(ms):.2f}" if ms else "–"]
            for h in hilos:
                medidas = [numero(f["aceleracion"]) for f in pool.get((escenario, h), [])]
                medidas = [m for m in medidas if m is not None]
                if not medidas:
                    fila.append("–")
                    continue
                aceleracion = statistics.median(medidas)
                if comparar_con is not None:
                    base = comparar_con.get((escenario, h)) if escenario not in SIN_TECHO else None
                    fila.append(f"{aceleracion:.2f} ({100 * aceleracion / base:.0f} %)" if base else f"{aceleracion:.2f}")
                else:
                    tiempos = [t for t in (numero(f["mediana_ms"]) for f in pool[(escenario, h)]) if t]
                    techo = self.techo(fase, escenario, h)
                    if techo and tiempos:
                        porcentaje = 100 / statistics.median(tiempos) / techo
                        fila.append(f"{aceleracion:.2f} ({porcentaje:.0f} %)")
                    else:
                        fila.append(f"{aceleracion:.2f}")
            filas.append(fila)
        self.revisar_dispersion(fase, pool)
        return tabla(["escenario", "sec. ms"] + [f"{h} h" for h in hilos], filas)

    def aceleraciones_reales(self):
        pool, _ = self.agrupar(self.rondas)
        resultado = {}
        for clave, filas in pool.items():
            medidas = [m for m in (numero(f["aceleracion"]) for f in filas) if m is not None]
            if medidas:
                resultado[clave] = statistics.median(medidas)
        return resultado

    def revisar_dispersion(self, fase, pool):
        peores = []
        for (escenario, h), filas in pool.items():
            for f in filas:
                mediana, minimo, maximo = numero(f["mediana_ms"]), numero(f["min_ms"]), numero(f["max_ms"])
                if mediana and minimo is not None and maximo is not None:
                    dispersion = 100 * (maximo - minimo) / mediana
                    if dispersion > DISPERSION_ALTA:
                        peores.append((dispersion, escenario, h))
        if peores:
            peores.sort(reverse=True)
            lista = ", ".join(f"{e} con {h} h ({d:.0f} %)" for d, e, h in peores[:5])
            self.avisos.append(f"Fase {fase}: {len(peores)} medidas con dispersión interna > {DISPERSION_ALTA:.0f} %. "
                               f"Las peores: {lista}.")

    def tabla_variacion(self):
        if len(self.rondas) < 2:
            return None
        pool, _ = self.agrupar(self.rondas)
        hilos = sorted({h for _, h in pool})
        filas, altas = [], 0
        for escenario in ordenar_escenarios({e for e, _ in pool}):
            fila = [escenario]
            for h in hilos:
                tiempos = [numero(f["mediana_ms"]) for f in pool.get((escenario, h), [])]
                tiempos = [t for t in tiempos if t]
                if len(tiempos) < 2:
                    fila.append("–")
                    continue
                variacion = 100 * (max(tiempos) - min(tiempos)) / statistics.median(tiempos)
                if variacion > VARIACION_ALTA:
                    altas += 1
                    fila.append(f"**{variacion:.0f}**")
                else:
                    fila.append(f"{variacion:.0f}")
            filas.append(fila)
        if altas:
            self.avisos.append(f"Fase real: {altas} combinaciones varían más de un {VARIACION_ALTA:.0f} % entre rondas "
                               "(en negrita en su tabla). Esas no permiten comparar cambios pequeños.")
        return tabla(["escenario"] + [f"{h} h" for h in hilos], filas)

    def tabla_coste_por_tarea(self):
        pool, _ = self.agrupar(self.rondas)
        hilos = sorted({h for _, h in pool})
        filas = []
        for escenario in ("vacias", "trozos_128"):
            fila = [escenario]
            for h in hilos:
                valores = [numero(f["ns_por_tarea"]) for f in pool.get((escenario, h), [])]
                valores = [v for v in valores if v is not None]
                fila.append(f"{statistics.median(valores):.0f}" if valores else "–")
            filas.append(fila)
        return tabla(["escenario"] + [f"{h} h" for h in hilos], filas)

    def tabla_capacidad(self):
        cap = self.capacidad
        cabecera = ["escenario", "1 núcleo rápido solo, ms"]
        if cap["lento"]:
            cabecera.append("1 lento solo")
        presentes = [(n, t) for n, t in CONJUNTOS if n in cap["conjuntos"]]
        for nombre, texto in presentes:
            cabecera.append(f"{texto} ({cap['conjuntos'][nombre][0]})")
        filas = []
        for escenario in ordenar_escenarios(cap["t_ref"].keys()):
            fila = [escenario, f"{cap['t_ref'][escenario]:.2f}"]
            if cap["lento"]:
                valor = cap["lento"].get(escenario)
                fila.append(f"{valor:.2f}" if valor else "–")
            for nombre, _ in presentes:
                copias, rendimientos = cap["conjuntos"][nombre]
                rendimiento = rendimientos.get(escenario)
                if rendimiento and copias:
                    valor = rendimiento * cap["t_ref"][escenario]   # en «núcleos rápidos solos»
                    fila.append(f"{valor:.2f} ({valor / copias:.2f}/CPU)")
                else:
                    fila.append("–")
            filas.append(fila)
        return tabla(cabecera, filas)

    def tabla_contadores(self):
        filas_csv = leer_banco(self.carpeta / "contadores.csv")
        if not filas_csv:
            return None
        pool = [f for f in del_pool(filas_csv) if f.get("robadas_pct")]
        if not pool:
            self.avisos.append("contadores.csv no tiene contadores: ¿el binario se compiló sin ellos?")
            return None
        columnas = [
            ("robadas_pct", "robadas %", "{:.1f}"),
            ("robos_perdidos_por_robo", "robos perdidos por robo", "{:.2f}"),
            ("dentro_de_submit_pct", "dentro de Submit %", "{:.1f}"),
            ("workers_aparcados_por_ejecucion", "aparcados por ejecución", "{:.1f}"),
            ("workers_despertados_por_ejecucion", "despertados por ejecución", "{:.1f}"),
            ("wait_dormidos_por_ejecucion", "Wait dormidos por ejecución", "{:.1f}"),
        ]
        orden = {e: i for i, e in enumerate(ESCENARIOS)}
        pool.sort(key=lambda f: (orden.get(f["escenario"], 99), int(f["hilos"])))
        filas = []
        for f in pool:
            fila = [f["escenario"], f["hilos"]]
            for clave, _, formato in columnas:
                valor = numero(f.get(clave))
                fila.append(formato.format(valor) if valor is not None else "–")
            filas.append(fila)
        return tabla(["escenario", "hilos"] + [texto for _, texto, _ in columnas], filas)

    def tabla_perfstat(self):
        d = self.carpeta / "perfstat"
        if not d.is_dir():
            return None
        datos = {}
        for ruta in d.glob("*.txt"):
            coincidencia = re.match(r"(.+)_h(\d+)$", ruta.stem)
            if not coincidencia:
                continue
            valores = {}
            for linea in ruta.read_text(encoding="utf-8", errors="replace").splitlines():
                partes = linea.split(",")
                if not linea or linea.startswith("#") or len(partes) < 3:
                    continue
                evento = partes[2]
                if evento.startswith("cpu_core/"):
                    evento = "ciclos_rapidos"
                elif evento.startswith("cpu_atom/"):
                    evento = "ciclos_lentos"
                else:
                    evento = evento.split(":")[0]
                valor = numero(partes[0])
                if valor is not None:
                    valores[evento] = valor
            tiempo = ruta.with_suffix(".tiempo")
            valores["tiempo"] = numero(tiempo.read_text().strip()) if tiempo.exists() else None
            datos[(coincidencia.group(1), int(coincidencia.group(2)))] = valores
        if not datos:
            return None
        hay_lentos = any("ciclos_lentos" in v for v in datos.values())
        cabecera = ["escenario", "hilos", "tiempo real s", "CPU s", "CPU extra s", "CPUs ocupadas",
                    "cambios de contexto", "migraciones"]
        if hay_lentos:
            cabecera.append("ciclos en lentos %")
        orden = {e: i for i, e in enumerate(ESCENARIOS)}
        filas = []
        for (escenario, h) in sorted(datos, key=lambda c: (orden.get(c[0], 99), c[1])):
            v = datos[(escenario, h)]
            cpu = v.get("task-clock")
            cpu_s = cpu / 1000 if cpu is not None else None
            base = datos.get((escenario, 1), {}).get("task-clock")
            extra = (cpu - base) / 1000 if cpu is not None and base is not None and h != 1 else None
            tiempo = v.get("tiempo")
            fila = [
                escenario, str(h),
                f"{tiempo:.2f}" if tiempo else "–",
                f"{cpu_s:.2f}" if cpu_s is not None else "–",
                f"{extra:+.2f}" if extra is not None else "–",
                f"{cpu_s / tiempo:.2f}" if cpu_s is not None and tiempo else "–",
                f"{v['context-switches']:.0f}" if "context-switches" in v else "–",
                f"{v['cpu-migrations']:.0f}" if "cpu-migrations" in v else "–",
            ]
            if hay_lentos:
                rapidos, lentos = v.get("ciclos_rapidos"), v.get("ciclos_lentos")
                total = (rapidos or 0) + (lentos or 0)
                fila.append(f"{100 * (lentos or 0) / total:.0f}" if total else "–")
            filas.append(fila)
        return tabla(cabecera, filas)

    def tabla_latencia(self):
        d = self.carpeta / "latencia"
        if not d.is_dir():
            return None
        # Dos formatos de `perf sched latency`:
        #   antiguo:  Loom_bench:1234 |  12.3 ms |  100 | avg:  0.004 ms | max:  0.094 ms | max at: ...
        #   perf 6+:  Loom_bench:(16) | 810.2 ms |  563 |      7.741 us  |    273.184 us  |  589.25 s | ...
        # Cada valor lleva su unidad (ns, us, ms, s). Con varios hilos, perf puede dar una línea por hilo
        # o una sola agrupada «(N)»: se suman las veces, se promedia el retraso y se toma el mayor máximo.
        patron = re.compile(r"^\s*Loom\S*?:\S*\s*\|\s*[\d.]+\s*[a-zµ]+\s*\|\s*(\d+)\s*\|"
                            r"\s*(?:avg:\s*)?([\d.]+)\s*([a-zµ]+)\s*\|\s*(?:max:\s*)?([\d.]+)\s*([a-zµ]+)")
        a_us = {"ns": 1e-3, "us": 1.0, "µs": 1.0, "ms": 1e3, "s": 1e6}
        filas = []
        orden = {e: i for i, e in enumerate(ESCENARIOS)}
        rutas = []
        for ruta in d.glob("*.txt"):
            coincidencia = re.match(r"(.+)_h(\d+)$", ruta.stem)
            if coincidencia:
                rutas.append((orden.get(coincidencia.group(1), 99), int(coincidencia.group(2)), coincidencia.group(1), ruta))
        for _, h, escenario, ruta in sorted(rutas):
            veces, suma_us, maximo_us = 0, 0.0, 0.0
            for linea in ruta.read_text(encoding="utf-8", errors="replace").splitlines():
                coincidencia = patron.match(linea)
                if not coincidencia:
                    continue
                cambios, medio, u_medio, maximo, u_maximo = coincidencia.groups()
                if u_medio not in a_us or u_maximo not in a_us:
                    continue
                veces += int(cambios)
                suma_us += int(cambios) * float(medio) * a_us[u_medio]
                maximo_us = max(maximo_us, float(maximo) * a_us[u_maximo])
            if veces:
                filas.append([escenario, str(h), str(veces), f"{suma_us / veces:.1f}", f"{maximo_us:.0f}"])
            else:
                filas.append([escenario, str(h), "–", "–", "–"])
        if not filas:
            return None
        return tabla(["escenario", "hilos", "veces que se ejecutó", "retraso medio µs", "retraso máximo µs"], filas)

    # -- Informe --

    def informe(self):
        t = self.topo
        partes = [f"# Medidas de Loom · {t.get('FECHA', '?')}", ""]
        partes += [
            f"- **CPU:** {t.get('CPU_MODELO', '?')}",
            f"- **Topología:** {self.n} hilos lógicos · {len(self.rapidos)} núcleos rápidos"
            + (f" (+{len(self.hermanos_r)} hilos SMT)" if self.hermanos_r else "")
            + (f" · {len(self.lentos)} núcleos lentos" if self.lentos else " · sin núcleos lentos")
            + f" · {t.get('N_L3', '?')} L3",
            f"- **Sistema:** kernel {t.get('KERNEL', '?')} · planificador {t.get('PLANIFICADOR', '?')} · "
            f"perfil {t.get('PERFIL', '?')} · turbo {t.get('TURBO', '?')} · {t.get('ALIMENTACION', '?')}",
            f"- **Medida:** commit {t.get('COMMIT', '?')} · {t.get('REPETICIONES', '?')} repeticiones · "
            f"{len(self.rondas)} rondas" + (f" · etiqueta {t['ETIQUETA']}" if t.get("ETIQUETA") else ""),
            "",
            "**Cómo leerlo.** *Aceleración* = tiempo secuencial ÷ tiempo con el pool (medianas). Entre paréntesis, "
            "el **% del techo**: el rendimiento del pool dividido entre lo máximo que rinden esas mismas CPUs "
            "trabajando cada una por su cuenta, sin pool (fase capacidad). Un 100 % significa que el pool "
            "aprovecha toda la CPU; lo que falta hasta el 100 % es coste del pool (repartir, robar, despertar, "
            "esperar). `vacias` no tiene techo: no hace trabajo.",
            "",
        ]

        secciones = []

        if self.capacidad:
            secciones.append((
                "1. Techo de la CPU (fase capacidad)",
                "Una copia secuencial en cada CPU del conjunto, todas a la vez y sin pool. Cada celda dice "
                "cuántos núcleos rápidos trabajando solos equivale el conjunto (y cuánto aporta cada CPU). "
                "Es la aceleración máxima posible con esas CPUs. «1 lento solo» es un núcleo lento comparado "
                "con uno rápido. Si el valor por CPU de «rápidos» baja de 1, es el turbo: con todos los "
                "núcleos ocupados la frecuencia baja.",
                self.tabla_capacidad(),
            ))

        if self.rondas:
            secciones.append((
                "2. Escalado real (sin restricciones)",
                "Como lo usaría el juego: el sistema decide dónde va cada hilo. Mediana de las rondas. "
                "El techo supone que Linux llena primero los núcleos rápidos, luego los lentos y por "
                "último los segundos hilos (SMT); es una aproximación.",
                self.tabla_aceleracion("real", self.rondas),
            ))
            variacion = self.tabla_variacion()
            if variacion:
                secciones.append((
                    "2b. Variación entre rondas (%)",
                    f"(máx − mín) ÷ mediana del tiempo entre rondas. Por encima del {VARIACION_ALTA:.0f} % "
                    "(en negrita) no te fíes de esa celda para comparar cambios.",
                    variacion,
                ))
            secciones.append((
                "2c. Coste por tarea (ns)",
                "Tiempo por tarea cuando las tareas casi no hacen nada: es el coste del pool.",
                self.tabla_coste_por_tarea(),
            ))

        for fase, titulo_fase, texto in [
            ("homogeneo", "3. Un hilo por núcleo rápido (fase homogeneo)",
             "Núcleos iguales, sin SMT ni núcleos lentos: la valoración más limpia del pool."),
            ("hibrido", "4. Núcleos rápidos y lentos (fase hibrido)",
             "Se añaden los núcleos lentos, sin SMT."),
            ("smt", "5. Con SMT en los núcleos rápidos (fase smt)",
             "Los dos hilos de cada núcleo rápido, sin núcleos lentos."),
            ("l3", "6. Una sola L3 (fase l3)",
             "Solo los núcleos rápidos que comparten L3. Compárala con la fase homogeneo con los mismos hilos."),
        ]:
            filas = leer_banco(self.carpeta / f"{fase}.csv")
            if filas:
                secciones.append((titulo_fase, texto, self.tabla_aceleracion(fase, [filas])))

        contadores = self.tabla_contadores()
        if contadores:
            secciones.append((
                "7. Contadores del pool (fase contadores)",
                "Compilación con contadores, sin restricciones. *Aparcados/despertados por ejecución*: si se "
                "acercan al número de Fork_join por ejecución multiplicado por los workers, los workers se "
                "duermen entre un grupo de tareas y el siguiente.",
                contadores,
            ))

        perfstat = self.tabla_perfstat()
        if perfstat:
            secciones.append((
                "8. CPU consumida (fase perfstat)",
                "perf stat de una ejecución completa de Loom_bench con un escenario, que incluye la pasada "
                "secuencial. *CPU extra* = CPU con esos hilos − CPU con 1 hilo: lo que cuesta repartir, "
                "girar en vacío y dormir/despertar. *CPUs ocupadas* = CPU ÷ tiempo real.",
                perfstat,
            ))

        latencia = self.tabla_latencia()
        if latencia:
            secciones.append((
                "9. Latencia al despertar (fase latencia)",
                "perf sched: retraso entre que un hilo de Loom_bench pasa a estar listo y empieza a ejecutarse, "
                "sumando todos los hilos. Compáralo con lo que dura el trabajo de cada hilo en un sistema de "
                "frames (unos 320 µs ÷ hilos).",
                latencia,
            ))

        carga = leer_banco(self.carpeta / "carga.csv")
        if carga:
            secciones.append((
                "10. Con carga externa (fase carga)",
                "stress-ng ocupando un cuarto de las CPUs. Entre paréntesis, la aceleración comparada con la "
                "de la fase real con los mismos hilos. Con más hilos que CPUs, un pool que gira en vacío se hunde.",
                self.tabla_aceleracion("carga", [carga], comparar_con=self.aceleraciones_reales() or None),
            ))

        for titulo_seccion, texto, contenido in secciones:
            if contenido:
                partes += [f"## {titulo_seccion}", "", texto, "", contenido, ""]

        fallos = self.carpeta / "fallos.txt"
        if fallos.exists():
            for linea in fallos.read_text(encoding="utf-8", errors="replace").splitlines():
                self.avisos.append(f"Falló: `{linea}`")
        if not self.capacidad:
            self.avisos.append("No hay fase capacidad: no se puede calcular el % del techo.")
        if self.avisos:
            partes += ["## Avisos", ""] + [f"- {a}" for a in self.avisos] + [""]
        return "\n".join(partes)


def main():
    if len(sys.argv) != 2:
        print(__doc__.strip())
        return 2
    carpeta = Path(sys.argv[1]).resolve()
    if not (carpeta / "topologia.env").exists():
        print(f"{carpeta} no parece una carpeta de scripts/medir.sh (falta topologia.env)", file=sys.stderr)
        return 1
    texto = Analisis(carpeta).informe()
    (carpeta / "resumen.md").write_text(texto, encoding="utf-8")
    print(texto)
    print(f"\nEscrito en {carpeta / 'resumen.md'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
