# Instalar gtopt paso a paso (Windows, macOS)

*English version: [install-step-by-step.md](install-step-by-step.md).*

Esta guía es para quien nunca ha compilado un programa ni usado Linux.
gtopt funciona en Linux. En Windows funciona dentro de **WSL** (Windows
Subsystem for Linux), un Ubuntu Linux pequeño que Microsoft incluye en
Windows. No hace falta saber Linux: solo se copian y pegan unos pocos
comandos.

Hay dos caminos:

- **Caso 1:** instalar WSL y después instalar gtopt usted mismo (unos 15
  minutos).
- **Caso 2:** instalar WSL, instalar un asistente de IA (Claude Code o
  Kimi Code) y pedirle que instale gtopt por usted, explicando cada paso.

Ambos empiezan con la misma parte A.

## Qué se necesita

- Windows 10 (versión 22H2) o Windows 11, de 64 bits.
- Una cuenta de administrador en el PC. Solo se usa una vez, para
  activar WSL.
- Unos 10 GB libres en disco y conexión a internet.
- Al menos 8 GB de RAM. Los estudios grandes necesitan 16–32 GB.

## Cómo copiar y pegar en la terminal

- **PowerShell** (Windows): se pega con clic derecho o `Ctrl+V`.
- **Ubuntu** (la ventana de Linux): se pega con clic derecho o
  `Ctrl+Shift+V`. Ahí `Ctrl+C` **no** copia: detiene el comando que está
  corriendo.
- Pegue un comando a la vez, presione `Enter` y espere a que vuelva a
  aparecer el indicador (`$`) antes del siguiente.
- Cuando Linux pide la *contraseña*, no se ve nada al escribir, ni
  siquiera puntos. Es normal: escríbala y presione `Enter`.

## Parte A: instalar WSL con Ubuntu

1. Abra el menú Inicio y escriba **PowerShell**. Clic derecho en
   *Windows PowerShell* → **Ejecutar como administrador** → *Sí*.
2. Pegue este comando y presione `Enter`:

   ```powershell
   wsl --install -d Ubuntu-24.04
   ```

   Descarga cerca de 1 GB. Al terminar, **reinicie Windows** si lo pide.
3. Después de reiniciar se abre sola una ventana de *Ubuntu*. Si no se
   abre, busque **Ubuntu** en el menú Inicio. La primera vez pide:
   - un **nombre de usuario** en minúsculas, sin espacios ni tildes (por
     ejemplo `ana`);
   - una **contraseña**, dos veces. Anótela: Ubuntu la pide cuando
     instala programas. No tiene que ser la de Windows.
4. Cuando vea una línea que termina en `$`, Ubuntu está listo. Desde
   ahora, "abrir Ubuntu" significa: menú Inicio → **Ubuntu**.

Si `wsl --install` dice que la virtualización está desactivada, actívela
en la BIOS/UEFI del PC (suele llamarse *Intel VT-x*, *AMD-V* o *SVM*) o
pida ayuda a soporte informático. Si dice que WSL ya está instalado,
ejecute `wsl --update` y después `wsl --install -d Ubuntu-24.04`.

## Caso 1: instalar gtopt usted mismo

1. Abra Ubuntu y pegue:

   ```bash
   curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --python
   ```

   - El instalador descarga gtopt ya compilado (en Ubuntu 24.04 no hay
     que compilar nada) y sus herramientas Python, y los instala en
     `~/opt/gtopt`.
   - Puede pedir la contraseña de Ubuntu para instalar paquetes del
     sistema.
   - Tarda unos minutos.
2. **Cierre la ventana de Ubuntu y ábrala de nuevo**, para que encuentre
   los comandos nuevos.
3. Verifique la instalación:

   ```bash
   gtopt --version
   gtopt --solvers
   ```

   El primer comando muestra la versión. El segundo lista los solvers;
   debe aparecer `highs`.

Listo. Para actualizar gtopt, vuelva a ejecutar el comando del paso 1.
`install.sh --help` muestra todas las opciones; la
[guía de compilación](../BUILDING.md) cubre otros sistemas y la
compilación desde el código fuente.  `install.sh --all` descarga y compila
en orden todos los repositorios del proyecto (gtopt-lu, HiGHS-dse, gtopt,
gtopt-dynamics y gtopt-cases).

### Opcional: casos de ejemplo, interfaz gráfica y espacio de trabajo con IA

La opción `--ai` instala además casos de ejemplo, la interfaz gráfica
(GUI) y una carpeta de trabajo `~/gtopt-workspace`. Pregunta antes de
cada paso; presione `Enter` para aceptar la opción por defecto:

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --ai
```

## Caso 2: que un asistente de IA (Claude o Kimi) instale gtopt por usted

Claude Code (Anthropic) y Kimi Code (Moonshot AI) son asistentes de IA
que trabajan en la terminal. Pueden ejecutar la instalación, explicar
cada paso y resolver problemas. Los pasos dicen "Claude"; con Kimi son
iguales, con `kimi` en vez de `claude`.

1. Complete la parte A.
2. Abra Ubuntu e instale **un** asistente, Claude Code o Kimi Code, con
   su instalador oficial:

   ```bash
   # Claude Code (Anthropic)
   curl -fsSL https://claude.ai/install.sh | bash
   ```

   ```bash
   # o Kimi Code (Moonshot AI)
   curl -fsSL https://code.kimi.com/kimi-code/install.sh | bash
   ```

   Cierre la ventana de Ubuntu y ábrala de nuevo.
3. Inicie el asistente:

   ```bash
   claude      # o: kimi
   ```

   La primera vez pide entrar a su cuenta (Claude necesita un plan pagado
   o una cuenta de Anthropic Console; Kimi, una cuenta de Kimi). Si
   muestra un enlace, ábralo en el navegador de Windows, inicie sesión y
   vuelva. Inicie sesión usted mismo: nunca pegue contraseñas ni claves
   en el chat.
4. Escríbale esto al asistente (cópielo y péguelo; también puede escribirlo
   con sus palabras, en cualquier idioma):

   ```text
   Configura gtopt en este computador y conviértete en mi asistente de gtopt.
   Uso Windows con WSL (Ubuntu) y no sé Linux.

   1. Instala gtopt con su instalador oficial, en modo IA, con el perfil
      analyst y el servidor MCP:
        curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --ai --profile analyst --mcp
      Eso instala gtopt, las herramientas Python (plp2gtopt, run_gtopt, ...),
      el paquete de asistente de gtopt (instrucciones y skills) en el
      espacio de trabajo ~/gtopt-workspace, los casos de ejemplo, la
      interfaz gráfica (GUI) y el servidor MCP, y registra el servidor MCP
      en Claude Code.
   2. Antes de cada comando explícame en palabras simples qué hace y
      espera mi OK. Nunca me pidas contraseñas ni claves en el chat: cuando
      sudo pida mi contraseña de Ubuntu la escribo en la terminal.
   3. Servidor MCP: permítele correr casos (--mcp-allow-run) con a lo más
      2 corridas a la vez; sin descargas de red.
   4. GUI: iníciala en el puerto 5001, solo en localhost, y haz que
      arranque sola cuando arranque Ubuntu (unidad de usuario de
      systemd), si WSL tiene systemd. Después dime la dirección que debo
      abrir en el navegador de Windows.
   5. Verifica todo: gtopt --version, gtopt --solvers (debe estar HiGHS),
      resuelve el caso de ejemplo ieee_4b_ori con HiGHS, abre la GUI y
      revisa el servidor MCP (claude mcp get gtopt).
   6. Al final dame un resumen corto: qué quedó instalado y dónde, cómo
      volver a iniciarte en el espacio de trabajo, cómo abrir la GUI y tres
      cosas que te puedo pedir después.
   ```

5. Claude pide permiso antes de ejecutar cada comando. Lea la
   explicación y acepte. Cuando el instalador pida la contraseña de
   Ubuntu, escríbala **en la terminal**, no en el chat.
6. Al terminar, salga del asistente (escriba `/exit`) e inícielo de nuevo
   **dentro del espacio de trabajo**, para que cargue las skills de gtopt
   y el servidor MCP:

   ```bash
   cd ~/gtopt-workspace
   claude      # o: kimi
   ```

   De ahora en adelante, inicie el asistente siempre así.

**Con Kimi:** el instalador registra el servidor MCP solo en Claude Code,
Claude Desktop, Cursor y Codex. Después de la instalación, inicie `kimi`
dentro de `~/gtopt-workspace` y pídale: "Lee AGENTS.md y las skills de
.claude/skills/ y síguelas. Registra el servidor MCP de gtopt
(`gtopt-mcp --root ~/gtopt-workspace --allow-run`) en tu configuración
MCP, como describe docs/mcp.md de gtopt."

### Qué le instala Claude

| Pieza | Para qué sirve |
|---|---|
| `gtopt` en `~/opt/gtopt` | El optimizador, con los solvers HiGHS y CBC/CLP |
| Herramientas Python | `plp2gtopt`, `run_gtopt`, `gtopt_check_json`, ... para convertir, correr y revisar casos |
| `~/gtopt-workspace` | Su carpeta de trabajo: casos de ejemplo en `cases/`, bajo git |
| Paquete de asistente | `CLAUDE.md`, `AGENTS.md` y las skills en `.claude/skills/` |
| GUI | Una página web para editar casos, correrlos y ver resultados, en `http://localhost:5001` |
| Servidor MCP `gtopt-mcp` | Le da a Claude (y a Claude Desktop, Cursor, Codex) herramientas directas de gtopt: listar, revisar y correr casos, leer resultados |

Las skills le enseñan a Claude a trabajar con gtopt:

| Skill | Claude la usa para |
|---|---|
| `gtopt-install` | instalar, actualizar o reparar gtopt y sus solvers |
| `gtopt-wsl-setup` | configurar WSL: memoria, archivos, la GUI desde el navegador de Windows |
| `gtopt-cases` | preparar casos: obtenerlos o armarlos, convertirlos desde PLP, PLEXOS, pandapower/MATPOWER o PSS/E, revisarlos y correrlos |
| `gtopt-results` | leer los resultados: despacho, costos marginales, costos, inversiones; comparar corridas, exportar a Excel |
| `gtopt-gui` | iniciar y usar la interfaz gráfica |
| `gtopt-team-repo` | compartir casos con su equipo en un repositorio git |
| `gtopt-contribute` | reportar un problema o proponer una mejora a gtopt |

Para actualizar el paquete más adelante, pídale a Claude "actualiza el
paquete de asistente de gtopt" (ejecuta `install.sh --ai --update`; sus
notas propias fuera de los bloques marcados se conservan).

### Cómo usarlo

Pídale cosas a Claude con sus palabras, por ejemplo:

- "Corre el ejemplo ieee_9b y explícame el despacho y los costos
  marginales."
- "Prepara un caso con 3 barras, una planta solar de 100 MW, una batería
  y un diésel, y resuélvelo."
- "Convierte a gtopt el caso PLP de esta carpeta y compara los
  resultados."
- "Abre la GUI y muéstrame dónde cambiar la demanda."
- "¿Por qué el costo marginal es tan alto en la barra b3 en el bloque 5?"

La GUI también funciona sin Claude: abra `http://localhost:5001` en el
navegador de Windows. Si no abre, pídale a Claude "inicia la GUI de
gtopt".

## Consejos útiles

- **¿Dónde están mis archivos?** Guarde sus casos dentro de Ubuntu (por
  ejemplo en `~/gtopt-workspace`): es mucho más rápido que `C:\`. Para
  verlos desde el Explorador de Windows, escriba `explorer.exe .` en
  Ubuntu, o abra `\\wsl$\Ubuntu-24.04\home\<su usuario>`.
- **Memoria:** WSL usa como máximo la mitad de la RAM del PC. Para casos
  grandes puede subirla en un archivo
  `C:\Users\<su usuario>\.wslconfig`:

  ```ini
  [wsl2]
  memory=24GB
  ```

  Después ejecute `wsl --shutdown` en PowerShell y abra Ubuntu de nuevo.
- **Interfaz gráfica:** iníciela en Ubuntu con
  `gtopt_guisrv --port 5001` y abra `http://localhost:5001` en el
  navegador de Windows.
- **Desinstalar gtopt:**

  ```bash
  curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh | bash -s -- --uninstall
  ```

## Avanzado: Windows nativo (sin WSL) y macOS

Estos caminos **compilan gtopt desde el código fuente**. Son para quien
ya compila programas en C++. Son **experimentales**: el camino
recomendado es WSL (arriba) o Linux. Cuéntenos qué funciona y qué no en
[GitHub Discussions](https://github.com/gtopt-community/gtopt/discussions).

### Windows nativo (MSYS2 UCRT64, MinGW-w64 GCC)

Estado: gtopt y el plugin de HiGHS compilan y resuelven los casos de
ejemplo en Windows nativo. Todavía no hay instalador para Windows, y
faltan los plugins de solvers comerciales (CPLEX, Gurobi) y las
herramientas Python. Detalles:
[nota de diseño del port a Windows](design/windows-port.md) (en inglés).

1. Instale MSYS2 desde <https://www.msys2.org> y abra la terminal
   **MSYS2 UCRT64** (no "MSYS" ni "MINGW64").
2. Actualícelo, repitiendo el comando hasta que diga que no hay nada que
   hacer (la ventana puede cerrarse tras la primera vuelta: ábrala de
   nuevo):

   ```bash
   pacman -Syu
   ```

3. Instale el compilador y las dependencias:

   ```bash
   pacman -S --needed git mingw-w64-ucrt-x86_64-{gcc,lld,cmake,ninja,ccache,pkgconf,arrow,boost,highs,openblas,zstd,lz4,snappy,zlib,libsodium,doctest}
   ```

4. Clone y compile **dentro de su carpeta de usuario de Windows**.
   gtopt rechaza archivos de opciones y plugins en carpetas que otros
   usuarios pueden modificar, y carpetas como `C:\msys64` o `D:\` suelen
   serlo.

   ```bash
   cd "/c/Users/$USERNAME"
   git clone https://github.com/gtopt-community/gtopt.git
   cd gtopt
   cmake -S all --preset windows-msys2
   cmake --build build-windows-msys2
   ```

5. Verifique con un caso de ejemplo:

   ```bash
   build-windows-msys2/standalone/gtopt.exe --solver highs cases/ieee_4b_ori/ieee_4b_ori.json -d out_4b
   cat out_4b/solution.csv     # status optimal, obj_value 5000
   ```

   `gtopt.exe` funciona desde esa carpeta: las DLL que necesita se copian
   a su lado. Para usarlo desde otra carpeta, agregue la carpeta
   `build-windows-msys2/standalone` al `PATH`.

El Control inteligente de aplicaciones (Smart App Control, Windows 11)
puede bloquear programas sin firma compilados localmente. Si Windows
bloquea `gtopt.exe`, use WSL.

### macOS (Homebrew)

Estado: no se prueba con regularidad. gtopt necesita un compilador C++26:
el GCC 15 o más nuevo de Homebrew. El Clang de Apple es demasiado
antiguo.

1. Instale las herramientas de línea de comandos de Xcode y Homebrew:

   ```bash
   xcode-select --install
   /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
   ```

2. Instale el compilador y las dependencias:

   ```bash
   brew install gcc cmake ninja ccache pkgconf boost apache-arrow highs cbc zstd lz4 snappy libsodium
   ```

3. Clone y compile. La versión de Arrow de Homebrew suele ser distinta de
   la que gtopt fija en Linux; por eso `GTOPT_ALLOW_UNPINNED_ARROW`:

   ```bash
   git clone https://github.com/gtopt-community/gtopt.git
   cd gtopt
   gccver=$(brew list --versions gcc | awk '{print $2}' | cut -d. -f1)
   cmake -S all -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_C_COMPILER="gcc-$gccver" -DCMAKE_CXX_COMPILER="g++-$gccver" \
     -DGTOPT_ALLOW_UNPINNED_ARROW=ON
   cmake --build build
   ```

4. Verifique con un caso de ejemplo:

   ```bash
   build/standalone/gtopt --solver highs cases/ieee_4b_ori/ieee_4b_ori.json -d out_4b
   cat out_4b/solution.csv     # status optimal, obj_value 5000
   ```

La [guía de compilación](../BUILDING.md) lista todas las opciones de
compilación.

## Si algo falla

- `gtopt: command not found`: cierre Ubuntu y ábralo de nuevo, o ejecute
  `. ~/opt/gtopt/env`.
- El instalador se detuvo con un error: copie las últimas líneas y abra
  una pregunta en
  [GitHub Discussions](https://github.com/gtopt-community/gtopt/discussions)
  (Q&A), o péguelas a Claude (caso 2).
- Más detalle para usuarios con experiencia:
  [install-wsl.ps1](../install-wsl.ps1) automatiza la parte A más
  `install.sh --ai` desde PowerShell, y
  [la estructura de la instalación](install-layout.md) describe qué
  queda dónde.
