#!/usr/bin/env bash
#
# scripts/medir.sh: campaña completa de medidas de Loom_bench en Linux.
#
# Pensado para CachyOS (o Arch), pero vale en cualquier Linux con bash 4.4 o más nuevo.
# No tiene nada fijo de una máquina: lee la CPU en /sys y de ahí saca los grupos de CPUs
# y los números de hilos de cada fase.
#
# Qué hace, en orden:
#   1. Comprueba si la máquina está lista para medir (alimentación, perfil de energía, carga,
#      herramientas) y lo apunta. Con --comprobar se para aquí.
#   2. Lee la topología de la CPU: núcleos rápidos y lentos (CPU híbridas), SMT y cachés L3.
#   3. Compila Loom_bench en Release dos veces: sin contadores, para los tiempos, y con
#      contadores, para el diagnóstico.
#   4. Ejecuta las fases. Por defecto, todas las que tengan sentido en esta CPU. Las fases
#      del banco miden todos los backends del pool en el mismo CSV; perfstat y latencia miden
#      el programa entero, así que ejecutan Loom_bench una vez por backend (--backend).
#   5. Lo guarda todo en resultados/<fecha>_<máquina>_<commit>/ y, si hay python3, escribe
#      resumen.md con scripts/analizar.py.
#
# Uso: scripts/medir.sh --ayuda

set -euo pipefail
export LC_ALL=C   # salida de lscpu, perf y awk en inglés y con punto decimal, sea cual sea el idioma

RAIZ="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYS="${LOOM_MEDIR_SYSFS:-/sys}"   # solo para probar el script con un /sys falso (con --ensayo)
SYSCPU="$SYS/devices/system/cpu"
DIR_BASE="$RAIZ/projects/out/build/linux-release"
DIR_CONT="$RAIZ/projects/out/build/linux-release-contadores"
BIN_BASE="$DIR_BASE/Loom_bench"
BIN_CONT="$DIR_CONT/Loom_bench"
ESCENARIOS=(vacias trozos_128 trozos_1024 trozos_8192 grandes desiguales recursivo frames)
BACKENDS=(loom loom_grano1)    # backends del pool de Loom_bench (Loom_bench --lista)
TODAS_LAS_FASES=(latencia real capacidad homogeneo hibrido smt l3 contadores perfstat carga)
MAX_HILOS_BANCO=65   # Loom_bench admite como mucho 64 workers más el hilo del banco

# ---- Opciones ----

REPETICIONES=30
RONDAS=3
PAUSA=5
ETIQUETA=""
FASES_PEDIDAS=""
COMPILAR=1
ENSAYO=0
SOLO_COMPROBAR=0
FORZAR=0

ayuda() {
	cat <<'EOF'
Uso: scripts/medir.sh [opciones]

Mide el pool con Loom_bench en varias configuraciones de CPU y guarda los resultados en
resultados/<fecha>_<máquina>_<commit>[_etiqueta]/. Al final escribe resumen.md (necesita python3).

Opciones:
  --comprobar         solo comprueba la máquina y muestra su CPU y el plan; no mide nada
  --ensayo            muestra todas las órdenes que ejecutaría, sin compilar ni medir
  --fases a,b,...     solo esas fases (por defecto, todas las que tengan sentido)
  --repeticiones N    repeticiones que cuentan en cada medida (por defecto 30)
  --rondas N          veces que se repite la fase real (por defecto 3)
  --etiqueta texto    se añade al nombre de la carpeta (p. ej. sin_turbo)
  --pausa S           segundos de descanso entre fases (por defecto 5)
  --sin-compilar      usa los Loom_bench ya compilados
  --forzar            mide aunque haya avisos, sin preguntar
  --ayuda             muestra esta ayuda

Fases:
  latencia    perf sched: cuánto tarda un worker en ejecutarse desde que lo despiertan (pide sudo);
              una vez por backend
  real        sin restricciones, como en el juego; se repite --rondas veces
  capacidad   el techo de la CPU: una copia secuencial por CPU, todas a la vez, sin pool
  homogeneo   solo un hilo por núcleo rápido: la valoración más limpia del pool
  hibrido     núcleos rápidos y lentos, sin SMT (solo en CPU híbridas)
  smt         los dos hilos de cada núcleo rápido, sin los lentos (solo con SMT)
  l3          solo los núcleos rápidos de una L3 (solo si hay varias, p. ej. Ryzen con 2 CCD)
  contadores  compilación con contadores: robos, aparcados, despertados
  perfstat    perf stat: CPU consumida, cambios de contexto, migraciones; una vez por backend
  carga       con stress-ng ocupando un cuarto de las CPUs, y con más hilos que CPUs
EOF
}

error() { printf 'Error: %s\n' "$*" >&2; exit 2; }

while (( $# )); do
	case $1 in
		--comprobar) SOLO_COMPROBAR=1 ;;
		--ensayo) ENSAYO=1 ;;
		--sin-compilar) COMPILAR=0 ;;
		--forzar) FORZAR=1 ;;
		--ayuda|-h|--help) ayuda; exit 0 ;;
		--fases|--repeticiones|--rondas|--etiqueta|--pausa)
			(( $# >= 2 )) || error "$1 necesita un valor"
			case $1 in
				--fases) FASES_PEDIDAS=$2 ;;
				--repeticiones) REPETICIONES=$2 ;;
				--rondas) RONDAS=$2 ;;
				--etiqueta) ETIQUETA=$2 ;;
				--pausa) PAUSA=$2 ;;
			esac
			shift ;;
		*) error "opción desconocida: $1 (mira --ayuda)" ;;
	esac
	shift
done

[[ $REPETICIONES =~ ^[1-9][0-9]*$ ]] || error "--repeticiones tiene que ser un número mayor que 0"
[[ $RONDAS =~ ^[1-9][0-9]*$ ]] || error "--rondas tiene que ser un número mayor que 0"
[[ $PAUSA =~ ^[0-9]+$ ]] || error "--pausa tiene que ser un número de segundos"
ETIQUETA=${ETIQUETA//[^A-Za-z0-9_-]/_}

# ---- Utilidades ----

titulo() { printf '\n== %s ==\n' "$*"; }
info() { printf '%s\n' "$*"; }
unir() { local IFS=,; printf '%s' "$*"; }

# Lee un archivo de /sys. Si no existe o está vacío, devuelve el valor por defecto.
leer() {
	local valor=""
	if [[ -r $1 ]]; then valor=$(cat "$1" 2>/dev/null) || valor=""; fi
	if [[ -n $valor ]]; then printf '%s' "$valor"; else printf '%s' "${2:-}"; fi
}

# "0-3,8,10-11" -> una CPU por línea: 0 1 2 3 8 10 11
expandir() {
	local partes parte i salida=()
	IFS=, read -ra partes <<< "$1"
	for parte in "${partes[@]}"; do
		parte=${parte//[[:space:]]/}
		if [[ -z $parte ]]; then continue; fi
		if [[ $parte == *-* ]]; then
			for ((i = ${parte%-*}; i <= ${parte#*-}; i++)); do salida+=("$i"); done
		else
			salida+=("$parte")
		fi
	done
	if (( ${#salida[@]} )); then printf '%s\n' "${salida[@]}"; fi
}

# Primera CPU de una lista de /sys ("0-1" -> 0, "3,11" -> 3).
primera() { local partes; IFS=,- read -ra partes <<< "$1"; printf '%s' "${partes[0]}"; }

# Números únicos y ordenados entre 1 y el máximo del banco, separados por comas.
unicos() {
	local v salida=()
	for v in "$@"; do
		if (( v >= 1 && v <= MAX_HILOS_BANCO )); then salida+=("$v"); fi
	done
	unir $(printf '%s\n' "${salida[@]}" | sort -n -u)
}

# Hilos de 1 al máximo: todos si son 8 o menos; si no, 1, 2, 4 y saltos pares. Se añaden
# los valores obligatorios (los límites entre tipos de núcleo).
lista_hilos() {
	local max=$1; shift
	local paso v valores=(1 2 4 "$max" "$@")
	if (( max <= 8 )); then paso=1; else paso=$(( 2 * ((max + 15) / 16) )); fi
	for ((v = paso; v <= max; v += paso)); do valores+=("$v"); done
	local dentro=()
	for v in "${valores[@]}"; do
		if (( v <= max )); then dentro+=("$v"); fi
	done
	unicos "${dentro[@]}"
}

# Hilos entre a y b, con unos seis pasos como mucho.
entre() {
	local a=$1 b=$2 v valores=("$1" "$2")
	local paso=$(( (b - a + 5) / 6 ))
	if (( paso < 1 )); then paso=1; fi
	for ((v = a; v <= b; v += paso)); do valores+=("$v"); done
	unicos "${valores[@]}"
}

# ---- Topología de la CPU ----

# Marca como lentas las CPUs cuyo valor no llega al 85 % del mayor. Devuelve 1 si no hay
# datos o todos son parecidos.
marcar_lentas() {
	local -n valores=$1
	local c max=0 hay=0
	for c in "${CPUS[@]}"; do
		if (( ${valores[$c]} > max )); then max=${valores[$c]}; fi
	done
	(( max > 0 )) || return 1
	for c in "${CPUS[@]}"; do
		if (( ${valores[$c]} > 0 && ${valores[$c]} * 100 < max * 85 )); then LENTA[$c]=1; hay=1; fi
	done
	(( hay )) || return 1
	METODO="$2: las CPUs que no llegan al 85 % de la mayor son lentas"
}

# El núcleo rápido con más capacidad o frecuencia, sin contar el que se pasa.
mejor_rapido() {
	local c puntos mejor=-1 elegido=""
	for c in "${RAPIDOS[@]}"; do
		if [[ $c == "$1" ]]; then continue; fi
		puntos=$(( ${CAPAC[$c]} * 10000000 + ${FREQ[$c]} ))
		if (( c == 0 && ${#RAPIDOS[@]} > 1 )); then puntos=$(( puntos - 1 )); fi
		if (( puntos > mejor )); then mejor=$puntos; elegido=$c; fi
	done
	printf '%s' "$elegido"
}

detectar_topologia() {
	mapfile -t CPUS < <(expandir "$(leer "$SYSCPU/online")")
	if (( ${#CPUS[@]} == 0 )); then
		local d
		for d in "$SYSCPU"/cpu[0-9]*; do CPUS+=("${d##*cpu}"); done
		mapfile -t CPUS < <(printf '%s\n' "${CPUS[@]}" | sort -n)
	fi
	N=${#CPUS[@]}
	(( N > 0 )) || error "no se pueden leer las CPUs en $SYSCPU"

	declare -gA PRIMARIO=() FREQ=() CAPAC=() L3=() LENTA=()
	local c indice
	for c in "${CPUS[@]}"; do
		PRIMARIO[$c]=$(primera "$(leer "$SYSCPU/cpu$c/topology/thread_siblings_list" "$c")")
		FREQ[$c]=$(leer "$SYSCPU/cpu$c/cpufreq/cpuinfo_max_freq" 0)
		CAPAC[$c]=$(leer "$SYSCPU/cpu$c/cpu_capacity" 0)
		L3[$c]=-
		for indice in "$SYSCPU/cpu$c"/cache/index*; do
			if [[ -d $indice && $(leer "$indice/level") == 3 ]]; then
				L3[$c]=$(primera "$(leer "$indice/shared_cpu_list" "$c")")
			fi
		done
	done

	# Núcleos lentos: los E de Intel se listan en /sys/devices/cpu_atom. Si no, se comparan
	# la capacidad que da el kernel y, como último recurso, la frecuencia máxima.
	METODO="ninguno: todos los núcleos son iguales"
	local atomos
	atomos=$(leer "$SYS/devices/cpu_atom/cpus")
	if [[ -n $atomos ]]; then
		for c in $(expandir "$atomos"); do LENTA[$c]=1; done
		METODO="Intel híbrida: los núcleos E están en /sys/devices/cpu_atom/cpus"
	else
		marcar_lentas CAPAC "capacidad del kernel (cpu_capacity)" \
			|| marcar_lentas FREQ "frecuencia máxima" || true
	fi

	RAPIDOS=() LENTOS=() HERMANOS_R=() HERMANOS_L=()
	local p
	for c in "${CPUS[@]}"; do
		p=${PRIMARIO[$c]}
		if [[ -n ${LENTA[$p]:-} ]]; then
			if [[ $p == "$c" ]]; then LENTOS+=("$c"); else HERMANOS_L+=("$c"); fi
		else
			if [[ $p == "$c" ]]; then RAPIDOS+=("$c"); else HERMANOS_R+=("$c"); fi
		fi
	done
	NUM_RAPIDOS=${#RAPIDOS[@]}
	NUM_FISICOS=$(( ${#RAPIDOS[@]} + ${#LENTOS[@]} ))

	# CPUs de referencia: los dos núcleos rápidos de más capacidad o frecuencia. A igualdad, se
	# evita la CPU 0, que es la que más interrupciones atiende. Se miden los dos y se usa el más
	# rápido, para que un núcleo con mala suerte no mueva todo el techo.
	REF=$(mejor_rapido "")
	REF2=$(mejor_rapido "$REF")
	LENTO_REF=${LENTOS[0]:-}

	# Dominios de L3: los núcleos rápidos que comparten L3 con la CPU de referencia.
	N_L3=$(printf '%s\n' "${L3[@]}" | grep -v '^-$' | sort -u | wc -l || true)
	L3_RAPIDOS=()
	if [[ ${L3[$REF]} != - ]]; then
		for c in "${RAPIDOS[@]}"; do
			if [[ ${L3[$c]} == "${L3[$REF]}" ]]; then L3_RAPIDOS+=("$c"); fi
		done
	fi

	CPU_MODELO=$(awk -F': *' '/^model name/ { print $2; exit }' /proc/cpuinfo 2>/dev/null || true)
	CPU_MODELO=${CPU_MODELO:-desconocida}
}

resumen_topologia() {
	info "  CPU:              $CPU_MODELO"
	info "  Hilos lógicos:    $N · núcleos físicos: $NUM_FISICOS"
	info "  Núcleos rápidos:  ${#RAPIDOS[@]} (CPUs $(unir "${RAPIDOS[@]}"))"
	if (( ${#HERMANOS_R[@]} )); then
		info "    segundo hilo:   CPUs $(unir "${HERMANOS_R[@]}")"
	fi
	if (( ${#LENTOS[@]} )); then
		info "  Núcleos lentos:   ${#LENTOS[@]} (CPUs $(unir "${LENTOS[@]}"))"
		if (( ${#HERMANOS_L[@]} )); then info "    segundo hilo:   CPUs $(unir "${HERMANOS_L[@]}")"; fi
	else
		info "  Núcleos lentos:   ninguno"
	fi
	info "  Cómo se ha visto: $METODO"
	info "  Cachés L3:        $N_L3"
	info "  CPUs de referencia de la fase capacidad: $REF${REF2:+ y $REF2}"
}

# ---- Comprobaciones de la máquina ----

INFORME=()
AVISOS=0
FALTAN_OBLIGATORIAS=0
ok()      { INFORME+=("  [ok] $*"); }
aviso()   { INFORME+=("  [!!] $*"); AVISOS=$((AVISOS + 1)); }
nota()    { INFORME+=("  [--] $*"); }
arreglo() { INFORME+=("         -> $*"); }
hay() { command -v "$1" >/dev/null 2>&1; }

comprobar() {
	# Herramientas
	local h faltan=() opcionales=()
	for h in cmake ninja taskset; do hay "$h" || faltan+=("$h"); done
	if ! hay c++ && ! hay g++ && ! hay clang++; then faltan+=("compilador de C++"); fi
	if (( ${#faltan[@]} )); then
		aviso "Faltan herramientas obligatorias: ${faltan[*]}"
		if hay pacman; then arreglo "sudo pacman -S --needed base-devel cmake ninja"; fi
		FALTAN_OBLIGATORIAS=1
	else
		ok "Herramientas: cmake, ninja, taskset y compilador de C++"
	fi
	hay perf || opcionales+=("perf (fases perfstat y latencia)")
	hay stress-ng || opcionales+=("stress-ng (fase carga)")
	hay python3 || opcionales+=("python3 (resumen.md)")
	hay sudo || opcionales+=("sudo (fase latencia)")
	if (( ${#opcionales[@]} )); then
		local o
		for o in "${opcionales[@]}"; do nota "No está $o: esa parte se salta"; done
		if hay pacman; then arreglo "sudo pacman -S --needed perf stress-ng python"; fi
	fi

	# Alimentación. Las baterías de ratones y mandos (scope Device) no cuentan.
	local bateria=0 red=0 fuente
	for fuente in "$SYS"/class/power_supply/*; do
		[[ -r $fuente/type ]] || continue
		case $(leer "$fuente/type") in
			Battery) if [[ $(leer "$fuente/scope") != Device ]]; then bateria=1; fi ;;
			Mains|USB) if [[ $(leer "$fuente/online" 0) == 1 ]]; then red=1; fi ;;
		esac
	done
	if (( ! bateria )); then
		ok "Alimentación: sin batería (sobremesa)"; ALIMENTACION="sobremesa"
	elif (( red )); then
		ok "Alimentación: portátil enchufado"; ALIMENTACION="enchufado"
	else
		aviso "Alimentación: portátil con batería"; ALIMENTACION="batería"
		arreglo "enchúfalo: con batería la CPU baja la frecuencia"
	fi

	# Perfil de energía
	local gobernador epp driver perfil
	gobernador=$(leer "$SYSCPU/cpu0/cpufreq/scaling_governor")
	epp=$(leer "$SYSCPU/cpu0/cpufreq/energy_performance_preference")
	driver=$(leer "$SYSCPU/cpu0/cpufreq/scaling_driver")
	if hay powerprofilesctl; then
		perfil=$(powerprofilesctl get 2>/dev/null || echo "desconocido")
		PERFIL="powerprofilesctl: $perfil"
		if [[ $perfil == performance ]]; then
			ok "Perfil de energía: performance"
		else
			aviso "Perfil de energía: $perfil (tiene que ser performance)"
			arreglo "powerprofilesctl set performance"
		fi
	elif [[ -n $gobernador ]]; then
		PERFIL="gobernador $gobernador${epp:+, EPP $epp}"
		if [[ $gobernador == performance || $epp == performance ]]; then
			ok "Perfil de energía: $PERFIL"
		else
			aviso "Perfil de energía: $PERFIL (tiene que ser performance)"
			arreglo "sudo cpupower frequency-set -g performance"
		fi
	else
		PERFIL="no se puede leer"
		nota "Perfil de energía: no se puede leer (¿máquina virtual?)"
	fi
	if [[ -n $driver ]]; then nota "Frecuencia: driver $driver, gobernador ${gobernador:-?}${epp:+, EPP $epp}"; fi

	# Turbo: no se cambia, solo se apunta.
	local sin_turbo boost
	sin_turbo=$(leer "$SYSCPU/intel_pstate/no_turbo")
	boost=$(leer "$SYSCPU/cpufreq/boost")
	if [[ -n $sin_turbo ]]; then
		if [[ $sin_turbo == 0 ]]; then TURBO=activo; else TURBO=desactivado; fi
	elif [[ -n $boost ]]; then
		if [[ $boost == 1 ]]; then TURBO=activo; else TURBO=desactivado; fi
	else
		TURBO="no se puede leer"
	fi
	nota "Turbo: $TURBO"

	# Planificador del kernel
	local estado
	estado=$(leer "$SYS/kernel/sched_ext/state")
	if [[ $estado == enabled ]]; then
		PLANIFICADOR="sched-ext $(leer "$SYS/kernel/sched_ext/root/ops" "?")"
	elif [[ $(leer /proc/sys/kernel/sched_bore 0) == 1 ]]; then
		PLANIFICADOR="BORE (el del kernel de CachyOS)"
	else
		PLANIFICADOR="EEVDF (el del kernel)"
	fi
	nota "Planificador: $PLANIFICADOR. Usa el mismo en las medidas que quieras comparar"

	# Carga
	local carga
	carga=$(cut -d' ' -f1 /proc/loadavg)
	if awk -v c="$carga" 'BEGIN { exit !(c > 1.0) }'; then
		aviso "Carga media del último minuto: $carga (hay algo usando la CPU)"
		arreglo "cierra el navegador, Steam, Discord, el IDE…; mira qué consume con: top -o %CPU"
	else
		ok "Carga media del último minuto: $carga"
	fi

	if hay perf; then
		nota "perf_event_paranoid = $(leer /proc/sys/kernel/perf_event_paranoid "?")"
	fi

	# Código
	COMMIT=sin-git COMMIT_LARGO=sin-git CAMBIOS=""
	if git -C "$RAIZ" rev-parse --git-dir >/dev/null 2>&1; then
		COMMIT=$(git -C "$RAIZ" rev-parse --short HEAD)
		COMMIT_LARGO=$(git -C "$RAIZ" rev-parse HEAD)
		if [[ -n $(git -C "$RAIZ" status --porcelain -- . ':(exclude)resultados' 2>/dev/null) ]]; then
			CAMBIOS=" (con cambios sin commit)"
			nota "Hay cambios sin commit: las medidas no corresponden exactamente al commit $COMMIT"
		else
			ok "Código: commit $COMMIT, sin cambios"
		fi
	fi
}

# ---- Plan de cada fase ----

calcular_plan() {
	HILOS_REAL=$(lista_hilos "$N" "$NUM_RAPIDOS" "$NUM_FISICOS")
	CPUS_HOMO=$(unir "${RAPIDOS[@]}")
	HILOS_HOMO=$(lista_hilos "$NUM_RAPIDOS")
	CPUS_HIB=$(unir "${RAPIDOS[@]}" "${LENTOS[@]}")
	HILOS_HIB=$(entre "$NUM_RAPIDOS" "$NUM_FISICOS")
	CPUS_SMT=$(unir "${RAPIDOS[@]}" "${HERMANOS_R[@]}")
	HILOS_SMT=$(unicos "$NUM_RAPIDOS" $(( NUM_RAPIDOS + ${#HERMANOS_R[@]} / 2 )) $(( NUM_RAPIDOS + ${#HERMANOS_R[@]} )))
	CPUS_L3=$(unir "${L3_RAPIDOS[@]}")
	HILOS_L3=$(lista_hilos "${#L3_RAPIDOS[@]}")
	HILOS_CONT=$(unicos 1 2 4 "$NUM_RAPIDOS" "$NUM_FISICOS" "$N")
	HILOS_PERF=$(unicos 1 "$NUM_RAPIDOS" "$N")
	HILOS_LAT=$(unicos "$NUM_RAPIDOS" "$N")
	K_STRESS=$(( N / 4 > 0 ? N / 4 : 1 ))
	HILOS_CARGA=$(unicos "$NUM_RAPIDOS" "$N" $(( N + N / 2 )))

	# Conjuntos de la fase capacidad: rápidos; más lentos; rápidos con SMT; todas.
	CONJUNTOS=("rapidos:$(unir "${RAPIDOS[@]}")")
	local mayor=$NUM_RAPIDOS
	if (( ${#LENTOS[@]} )); then
		CONJUNTOS+=("fisicos:$CPUS_HIB"); mayor=$NUM_FISICOS
		if (( ${#HERMANOS_R[@]} )); then
			CONJUNTOS+=("rapidos_smt:$CPUS_SMT")
			if (( NUM_RAPIDOS + ${#HERMANOS_R[@]} > mayor )); then mayor=$(( NUM_RAPIDOS + ${#HERMANOS_R[@]} )); fi
		fi
	fi
	if (( N > mayor )); then CONJUNTOS+=("todos:$(unir "${CPUS[@]}")"); fi
}

declare -A DESCRIPCION=(
	[latencia]="perf sched: retraso entre despertar a un worker y que se ejecute"
	[real]="sin restricciones, como en el juego"
	[capacidad]="techo de la CPU: una copia secuencial por CPU a la vez"
	[homogeneo]="un hilo por núcleo rápido: la valoración más limpia del pool"
	[hibrido]="núcleos rápidos y lentos, sin SMT"
	[smt]="los dos hilos de los núcleos rápidos, sin los lentos"
	[l3]="solo los núcleos rápidos de una L3"
	[contadores]="compilación con contadores del pool"
	[perfstat]="perf stat: CPU consumida, cambios de contexto, migraciones"
	[carga]="con stress-ng ocupando CPUs, y con más hilos que CPUs"
)

detalle() {
	case $1 in
		latencia) printf 'escenarios frames y vacias, backends %s, hilos %s' "$(unir "${BACKENDS[@]}")" "$HILOS_LAT" ;;
		real) printf 'hilos %s, %s rondas' "$HILOS_REAL" "$RONDAS" ;;
		capacidad)
			local conjunto nombres=()
			for conjunto in "${CONJUNTOS[@]}"; do nombres+=("${conjunto%%:*}"); done
			printf 'referencia CPUs %s%s; conjuntos %s' "$REF${REF2:+ y $REF2}" "${LENTO_REF:+, lento solo CPU $LENTO_REF}" "${nombres[*]}" ;;
		homogeneo) printf 'CPUs %s, hilos %s' "$CPUS_HOMO" "$HILOS_HOMO" ;;
		hibrido) printf 'CPUs %s, hilos %s' "$CPUS_HIB" "$HILOS_HIB" ;;
		smt) printf 'CPUs %s, hilos %s' "$CPUS_SMT" "$HILOS_SMT" ;;
		l3) printf 'CPUs %s, hilos %s' "$CPUS_L3" "$HILOS_L3" ;;
		contadores) printf 'hilos %s' "$HILOS_CONT" ;;
		perfstat) printf '%s escenarios, backends %s, hilos %s' "${#ESCENARIOS[@]}" "$(unir "${BACKENDS[@]}")" "$HILOS_PERF" ;;
		carga) printf 'stress-ng en %s CPUs; hilos %s' "$K_STRESS" "$HILOS_CARGA" ;;
	esac
}

# aplicable <fase>: verdadero si la fase tiene sentido aquí; si no, deja el motivo en MOTIVO.
CONTADORES_OK=1
aplicable() {
	MOTIVO=""
	case $1 in
		latencia)
			if ! hay perf; then MOTIVO="no está perf"; elif ! hay sudo; then MOTIVO="no está sudo"; fi ;;
		perfstat) hay perf || MOTIVO="no está perf" ;;
		carga) hay stress-ng || MOTIVO="no está stress-ng" ;;
		homogeneo)
			if (( NUM_RAPIDOS < 2 )); then MOTIVO="solo hay un núcleo rápido"
			elif (( N == NUM_RAPIDOS )); then MOTIVO="todas las CPUs son núcleos rápidos sin SMT: sería igual que la fase real"; fi ;;
		hibrido) (( ${#LENTOS[@]} )) || MOTIVO="no hay núcleos lentos" ;;
		smt) (( ${#HERMANOS_R[@]} )) || MOTIVO="los núcleos rápidos no tienen SMT" ;;
		l3)
			if (( N_L3 < 2 )); then MOTIVO="hay una sola L3"
			elif (( ${#L3_RAPIDOS[@]} < 2 || ${#L3_RAPIDOS[@]} >= NUM_RAPIDOS )); then MOTIVO="todos los núcleos rápidos comparten L3"; fi ;;
		contadores) (( CONTADORES_OK )) || MOTIVO="no se pudo compilar con contadores" ;;
	esac
	[[ -z $MOTIVO ]]
}

mostrar_plan() {
	local fase
	for fase in "${FASES[@]}"; do
		if aplicable "$fase"; then
			printf '  [x] %-11s %s\n      %s\n' "$fase" "${DESCRIPCION[$fase]}" "$(detalle "$fase")"
		else
			printf '  [ ] %-11s se salta: %s\n' "$fase" "$MOTIVO"
		fi
	done
}

# ---- Ejecución ----

FALLOS=()
PIDS_FONDO=()
PID_STRESS=""

limpiar() {
	local pid
	for pid in "${PIDS_FONDO[@]}"; do
		pkill -P "$pid" 2>/dev/null || true
		kill "$pid" 2>/dev/null || true
	done
	if [[ -n $PID_STRESS ]]; then kill "$PID_STRESS" 2>/dev/null || true; fi
}
trap limpiar EXIT
trap 'printf "\nInterrumpido.\n"; exit 130' INT TERM

# correr <log> <orden...>: ejecuta la orden con la salida en el log. Con --ensayo solo la escribe.
correr() {
	local log=$1; shift
	if (( ENSAYO )); then local orden="$*"; printf '    $ %s\n' "${orden//"$RAIZ"\//}"; return 0; fi
	mkdir -p "$(dirname "$log")"
	"$@" >"$log" 2>&1 && return 0
	local codigo=$?
	printf '    FALLO (código %d): %s\n    Últimas líneas de %s:\n' "$codigo" "$*" "${log#"$RAIZ"/}"
	tail -n 5 "$log" | sed 's/^/      /'
	FALLOS+=("$*")
	return 1
}

# banco <binario> <cpus o -> <nombre> <argumentos de Loom_bench...>
# Escribe <nombre>.csv en la carpeta de resultados y <nombre>.log en logs/.
banco() {
	local binario=$1 cpus=$2 nombre=$3; shift 3
	local orden=()
	if [[ $cpus != - ]]; then orden=(taskset -c "$cpus"); fi
	orden+=("$binario" --repeticiones "$REPETICIONES" --csv "$OUT/$nombre.csv" "$@")
	if (( ! ENSAYO )); then mkdir -p "$(dirname "$OUT/$nombre.csv")"; fi
	correr "$LOGS/$nombre.log" "${orden[@]}"
}

descansar() {
	if (( ! ENSAYO && PAUSA > 0 )); then sleep "$PAUSA"; fi
}

compilar() {
	info "  Release sin contadores -> ${DIR_BASE#"$RAIZ"/}"
	correr "$LOGS/compilar/base_configurar.log" cmake --preset linux-release -DLOOM_FORCE_POOL_COUNTERS=OFF || return 1
	correr "$LOGS/compilar/base_compilar.log" cmake --build "$DIR_BASE" --target Loom_bench || return 1
	if [[ " ${FASES[*]} " == *" contadores "* ]]; then
		info "  Release con contadores -> ${DIR_CONT#"$RAIZ"/}"
		correr "$LOGS/compilar/contadores_configurar.log" cmake --preset linux-release -B "$DIR_CONT" -DLOOM_FORCE_POOL_COUNTERS=ON \
			&& correr "$LOGS/compilar/contadores_compilar.log" cmake --build "$DIR_CONT" --target Loom_bench \
			|| CONTADORES_OK=0
	fi
}

# Ejecuta una medida mínima y mira la cabecera: tiene que ser Release y tener los contadores
# como se espera.
verificar_binario() {
	local binario=$1 contadores=$2 salida
	if [[ ! -x $binario ]]; then info "  No existe $binario"; return 1; fi
	salida=$("$binario" --hilos 1 --escenario vacias --repeticiones 1 --calentamiento 0 \
		--backend "$(unir "${BACKENDS[@]}")" 2>&1) || true
	if grep -q -e '^Argumento no válido: --backend' -e '^Backend desconocido' <<< "$salida"; then
		info "  ${binario#"$RAIZ"/} no admite --backend $(unir "${BACKENDS[@]}"): vuelve a compilarlo (sin --sin-compilar)"
		return 1
	fi
	if ! grep -q '^Configuración: *Release' <<< "$salida"; then
		info "  ${binario#"$RAIZ"/} no está compilado en Release"; return 1
	fi
	if ! grep -q "^Contadores: *$contadores" <<< "$salida"; then
		info "  ${binario#"$RAIZ"/}: se esperaban los contadores $contadores"; return 1
	fi
	grep -E '^(Compilador|Configuración|Contadores):' <<< "$salida" | sed 's/^/  /'
}

fase_real() {
	local ronda
	for ((ronda = 1; ronda <= RONDAS; ronda++)); do
		info "  Ronda $ronda de $RONDAS"
		banco "$BIN_BASE" - "real/ronda$ronda" --hilos "$HILOS_REAL" || true
	done
}

# Una copia de Loom_bench --hilos 1 fijada a cada CPU del conjunto, todas a la vez. Las que
# acaban antes siguen ocupando su CPU con un bucle hasta que acaban todas: así ninguna mide
# al final con la máquina medio vacía y más turbo.
capacidad_conjunta() {
	local nombre=$1 lista=$2 cpus c
	mapfile -t cpus < <(expandir "$lista")
	local d="$OUT/capacidad/$nombre" registros="$LOGS/capacidad/$nombre" total=${#cpus[@]}
	info "  $nombre: $total copias a la vez (CPUs $lista)"
	if (( ENSAYO )); then
		printf '    $ taskset -c <cpu> %s --hilos 1 --repeticiones %s --csv %s/cpu<cpu>.csv   (una por CPU, todas a la vez)\n' \
			"${BIN_BASE#"$RAIZ"/}" "$REPETICIONES" "${d#"$RAIZ"/}"
		return 0
	fi
	mkdir -p "$d" "$registros"
	rm -f "$d"/fin_*
	PIDS_FONDO=()
	for c in "${cpus[@]}"; do
		taskset -c "$c" bash -c '
			"$1" --hilos 1 --repeticiones "$2" --csv "$3/cpu$4.csv" > "$5/cpu$4.log" 2>&1
			echo $? > "$3/fin_$4"
			while :; do
				for ((i = 0; i < 100000; i++)); do :; done
				terminadas=("$3"/fin_*)
				if (( ${#terminadas[@]} >= $6 )); then break; fi
			done' _ "$BIN_BASE" "$REPETICIONES" "$d" "$c" "$registros" "$total" &
		PIDS_FONDO+=("$!")
	done
	wait
	PIDS_FONDO=()
	local fallidas=0
	for c in "${cpus[@]}"; do
		if [[ $(leer "$d/fin_$c" 1) != 0 ]]; then fallidas=$((fallidas + 1)); fi
	done
	rm -f "$d"/fin_*
	if (( fallidas )); then
		info "    FALLO: $fallidas copias no acabaron bien (mira ${registros#"$RAIZ"/})"
		FALLOS+=("capacidad $nombre: $fallidas copias")
	fi
}

fase_capacidad() {
	info "  Referencia: una copia sola en la CPU $REF${REF2:+ y después en la $REF2}"
	banco "$BIN_BASE" "$REF" capacidad/ref --hilos 1 || true
	if [[ -n $REF2 ]]; then banco "$BIN_BASE" "$REF2" capacidad/ref2 --hilos 1 || true; fi
	if [[ -n $LENTO_REF ]]; then
		info "  Un núcleo lento solo: CPU $LENTO_REF"
		banco "$BIN_BASE" "$LENTO_REF" capacidad/lento_solo --hilos 1 || true
	fi
	local conjunto
	for conjunto in "${CONJUNTOS[@]}"; do
		capacidad_conjunta "${conjunto%%:*}" "${conjunto#*:}"
	done
}

fase_homogeneo() { banco "$BIN_BASE" "$CPUS_HOMO" homogeneo --hilos "$HILOS_HOMO" || true; }
fase_hibrido()   { banco "$BIN_BASE" "$CPUS_HIB" hibrido --hilos "$HILOS_HIB" || true; }
fase_smt()       { banco "$BIN_BASE" "$CPUS_SMT" smt --hilos "$HILOS_SMT" || true; }
fase_l3()        { banco "$BIN_BASE" "$CPUS_L3" l3 --hilos "$HILOS_L3" || true; }
fase_contadores() { banco "$BIN_CONT" - contadores --hilos "$HILOS_CONT" || true; }

fase_perfstat() {
	local eventos="task-clock,context-switches,cpu-migrations"
	if [[ -d $SYS/devices/cpu_core && -d $SYS/devices/cpu_atom ]]; then
		eventos+=",cpu_core/cycles/,cpu_atom/cycles/"   # ciclos en núcleos P y en núcleos E
	fi
	# Un backend por ejecución: perf stat cuenta el programa entero. Los backends se alternan
	# dentro de cada escenario y número de hilos para medirlos en las mismas condiciones.
	local escenario hilos backend nombre inicio
	for escenario in "${ESCENARIOS[@]}"; do
		for hilos in ${HILOS_PERF//,/ }; do
			for backend in "${BACKENDS[@]}"; do
				nombre="perfstat/$backend/${escenario}_h$hilos"
				if (( ! ENSAYO )); then mkdir -p "$OUT/perfstat/$backend"; fi
				inicio=$(date +%s.%N)
				if correr "$LOGS/$nombre.log" perf stat -x, -e "$eventos" -o "$OUT/$nombre.txt" -- \
					"$BIN_BASE" --backend "$backend" --escenario "$escenario" --hilos "$hilos" \
					--repeticiones "$REPETICIONES"; then
					if (( ! ENSAYO )); then
						awk -v a="$inicio" -v b="$(date +%s.%N)" 'BEGIN { printf "%.3f\n", b - a }' > "$OUT/$nombre.tiempo"
					fi
				fi
			done
		done
	done
}

fase_latencia() {
	local escenario hilos backend base
	for escenario in frames vacias; do
		for hilos in ${HILOS_LAT//,/ }; do
			for backend in "${BACKENDS[@]}"; do
				base="$OUT/latencia/$backend/${escenario}_h$hilos"
				if (( ! ENSAYO )); then mkdir -p "$OUT/latencia/$backend"; fi
				correr "$LOGS/latencia/$backend/${escenario}_h$hilos.log" sudo perf sched record -o "$base.data" -- \
					"$BIN_BASE" --backend "$backend" --escenario "$escenario" --hilos "$hilos" --repeticiones 5 || continue
				correr "$base.txt" sudo perf sched latency -i "$base.data" --sort max || true
				if (( ! ENSAYO )); then sudo rm -f "$base.data" "$base.data.old"; fi
			done
		done
	done
}

fase_carga() {
	info "  stress-ng ocupa $K_STRESS CPUs sin fijarlas; Loom_bench con hilos $HILOS_CARGA"
	if (( ENSAYO )); then
		printf '    $ stress-ng --cpu %s --timeout 2h --quiet &\n' "$K_STRESS"
		banco "$BIN_BASE" - carga --hilos "$HILOS_CARGA"
		printf '    $ kill <stress-ng>\n'
		return 0
	fi
	stress-ng --cpu "$K_STRESS" --timeout 2h --quiet >"$LOGS/stress-ng.log" 2>&1 &
	PID_STRESS=$!
	sleep 2
	banco "$BIN_BASE" - carga --hilos "$HILOS_CARGA" || true
	kill "$PID_STRESS" 2>/dev/null || true
	wait "$PID_STRESS" 2>/dev/null || true
	PID_STRESS=""
}

guardar_sistema() {
	{
		echo "Medidas de Loom"
		echo "Fecha:          $(date '+%Y-%m-%d %H:%M:%S %z')"
		echo "Etiqueta:       ${ETIQUETA:-(ninguna)}"
		echo "Commit:         $COMMIT_LARGO$CAMBIOS"
		echo "Máquina:        $(uname -n)"
		echo "Sistema:        $(. /etc/os-release 2>/dev/null; echo "${PRETTY_NAME:-desconocido}")"
		echo "Kernel:         $(uname -r)"
		echo "Planificador:   $PLANIFICADOR"
		echo "Perfil:         $PERFIL"
		echo "Turbo:          $TURBO"
		echo "Alimentación:   $ALIMENTACION"
		echo "Repeticiones:   $REPETICIONES · rondas de la fase real: $RONDAS"
		echo "Fases:          $(unir "${FASES[@]}")"
		echo "CMake:          $(cmake --version 2>/dev/null | sed -n 1p)"
		echo "perf:           $(perf --version 2>/dev/null || echo no está)"
		echo
		echo "Topología"
		resumen_topologia
		echo
		echo "Comprobaciones"
		printf '%s\n' "${INFORME[@]}"
		echo
		echo "Plan"
		mostrar_plan
		echo
		echo "lscpu"
		lscpu 2>/dev/null || true
		echo
		echo "lscpu -e"
		lscpu -e=CPU,CORE,SOCKET,NODE,CACHE,MAXMHZ,ONLINE 2>/dev/null || lscpu -e 2>/dev/null || true
		if [[ -n $CAMBIOS ]]; then
			echo
			echo "git status"
			git -C "$RAIZ" status --short 2>/dev/null || true
		fi
	} > "$OUT/sistema.txt"

	{
		echo "N=$N"
		echo "RAPIDOS=$(unir "${RAPIDOS[@]}")"
		echo "LENTOS=$(unir "${LENTOS[@]}")"
		echo "HERMANOS_RAPIDOS=$(unir "${HERMANOS_R[@]}")"
		echo "HERMANOS_LENTOS=$(unir "${HERMANOS_L[@]}")"
		echo "REF=$REF${REF2:+,$REF2}"
		echo "LENTO_REF=$LENTO_REF"
		echo "N_L3=$N_L3"
		echo "L3_RAPIDOS=$(unir "${L3_RAPIDOS[@]}")"
		echo "METODO=$METODO"
		echo "CPU_MODELO=$CPU_MODELO"
		echo "KERNEL=$(uname -r)"
		echo "PLANIFICADOR=$PLANIFICADOR"
		echo "PERFIL=$PERFIL"
		echo "TURBO=$TURBO"
		echo "ALIMENTACION=$ALIMENTACION"
		echo "COMMIT=$COMMIT$CAMBIOS"
		echo "ETIQUETA=$ETIQUETA"
		echo "FECHA=$(date '+%Y-%m-%d %H:%M')"
		echo "REPETICIONES=$REPETICIONES"
		echo "RONDAS=$RONDAS"
	} > "$OUT/topologia.env"
}

# ---- Programa ----

cd "$RAIZ"

if [[ -n $FASES_PEDIDAS ]]; then
	FASES=()
	for fase in ${FASES_PEDIDAS//,/ }; do
		[[ " ${TODAS_LAS_FASES[*]} " == *" $fase "* ]] || error "fase desconocida: $fase (mira --ayuda)"
	done
	# En el orden de siempre, aunque se pidan en otro.
	for fase in "${TODAS_LAS_FASES[@]}"; do
		if [[ ",$FASES_PEDIDAS," == *",$fase,"* ]]; then FASES+=("$fase"); fi
	done
else
	FASES=("${TODAS_LAS_FASES[@]}")
fi

detectar_topologia
comprobar
calcular_plan

titulo "CPU"
resumen_topologia
titulo "Comprobaciones"
printf '%s\n' "${INFORME[@]}"
titulo "Plan"
mostrar_plan

if (( SOLO_COMPROBAR )); then
	echo
	if (( AVISOS )); then
		echo "Hay $AVISOS avisos [!!]: arréglalos con lo que pone en cada uno y vuelve a comprobar."
	else
		echo "Todo listo. Para medir: scripts/medir.sh"
	fi
	exit 0
fi

if (( FALTAN_OBLIGATORIAS && ! ENSAYO )); then
	error "faltan herramientas obligatorias (mira las comprobaciones)"
fi

if (( AVISOS && ! FORZAR && ! ENSAYO )); then
	echo
	if [[ -t 0 ]]; then
		read -rp "Hay $AVISOS avisos [!!]. ¿Medir de todos modos? [s/N] " respuesta
		[[ $respuesta == [sS]* ]] || { echo "No se mide nada."; exit 1; }
	else
		error "hay avisos y no hay terminal para preguntar: arréglalos o usa --forzar"
	fi
fi

CARPETA="$(date +%Y-%m-%d_%H%M)_$(uname -n)_${COMMIT}${ETIQUETA:+_$ETIQUETA}"
OUT="$RAIZ/resultados/$CARPETA"
LOGS="$OUT/logs"

if (( ENSAYO )); then
	titulo "Ensayo: órdenes que se ejecutarían (no se ejecuta nada)"
	info "  Carpeta: resultados/$CARPETA"
else
	if [[ " ${FASES[*]} " == *" latencia "* ]] && aplicable latencia; then
		echo
		echo "La fase latencia necesita sudo: perf sched graba el planificador de todo el sistema."
		if ! sudo -v; then
			echo "Sin sudo: se salta la fase latencia."
			FASES=("${FASES[@]/latencia/}")
		fi
	fi
	mkdir -p "$OUT" "$LOGS"
	guardar_sistema
	echo
	echo "Resultados en resultados/$CARPETA"
fi

titulo "Compilación"
if (( COMPILAR )); then
	compilar || error "no se pudo compilar Loom_bench (mira ${LOGS#"$RAIZ"/}/compilar)"
fi
if (( ! ENSAYO )); then
	verificar_binario "$BIN_BASE" desactivados || error "el Loom_bench sin contadores no vale para medir"
	if [[ " ${FASES[*]} " == *" contadores "* ]] && (( CONTADORES_OK )); then
		verificar_binario "$BIN_CONT" activos || CONTADORES_OK=0
	fi
	verificar_binario "$BIN_BASE" desactivados >> "$OUT/sistema.txt" 2>&1 || true
fi

inicio_total=$(date +%s)
for fase in "${FASES[@]}"; do
	if [[ -z $fase ]]; then continue; fi
	titulo "Fase $fase: ${DESCRIPCION[$fase]}"
	if ! aplicable "$fase"; then
		info "  Se salta: $MOTIVO"
		continue
	fi
	inicio_fase=$(date +%s)
	"fase_$fase"
	if (( ! ENSAYO )); then info "  ($(( $(date +%s) - inicio_fase )) s)"; fi
	descansar
done

if (( ENSAYO )); then
	echo
	echo "Fin del ensayo. Para medir de verdad, quita --ensayo."
	exit 0
fi

if (( ${#FALLOS[@]} )); then
	printf '%s\n' "${FALLOS[@]}" > "$OUT/fallos.txt"
fi

titulo "Resumen"
info "  Duración: $(( ($(date +%s) - inicio_total) / 60 )) min"
if hay python3; then
	python3 "$RAIZ/scripts/analizar.py" "$OUT" || echo "  No se pudo escribir el resumen (los CSV siguen en la carpeta)."
else
	echo "  No está python3: no se escribe resumen.md. Instálalo y ejecuta:"
	echo "    python3 scripts/analizar.py resultados/$CARPETA"
fi
echo
if (( ${#FALLOS[@]} )); then
	echo "Hubo ${#FALLOS[@]} fallos: están en resultados/$CARPETA/fallos.txt"
fi
echo "Resultados en resultados/$CARPETA"
