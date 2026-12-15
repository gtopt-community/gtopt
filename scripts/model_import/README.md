# model_import

Importador de modelos dinámicos Modelica (OpenIPSL / Dynawo) a un
**borrador** `models.json` del schema `gtopt-stab-models/1`, más la lista
de decisiones que la revisión asistida (humana obligatoria) debe
resolver. El consumidor del `models.json` es el cargador de modelos de
[gtopt-stability](https://github.com/marcelomatus/gtopt-stability).

```bash
# flatten con OMC desde el repo de OpenIPSL
python -m model_import ~/git/OpenIPSL OpenIPSL.Electrical.Controls.SEXS \
    --out catalog/pending/

# desarrollo sin OMC: flatten grabado en JSON (gtopt-stab-flat/1)
python -m model_import --from-fixture tests/fixtures/sexs_flat.json --out /tmp/
```

## Qué hace

1. **Flatten**: instancia la clase con OMC (OMPython, import lazy; su
   ausencia es un error claro) en un directorio temporal — los
   artefactos de OMC no tocan el repo — o carga un flatten serializado
   con `--from-fixture`.
2. **Emisión** (`_emit.py`): un bloque del grafo por componente mapeado
   en la tabla declarativa `KERNEL_MAP` (`_mapping.py`); las conexiones
   del flatten se traducen a aristas y a las entradas / salidas del
   modelo. Lo que el vocabulario de kernels no decide no se inventa:
   cada componente sin kernel, estructura no mapeable, sección `when`,
   ecuación suelta o parámetro de nivel modelo sin referencia produce un
   ítem de decisión en el `.decisions.json`.
3. **Salida**: `<model>.models.json` (`format: gtopt-stab-models/1`,
   campo `model` = `--model-name` o el último segmento de la clase en
   minúsculas) y `<model>.decisions.json`. La salida es un **borrador**:
   el campo `reference` lleva por omisión la marca "validación
   pendiente" (`--reference` lo fija).

## Códigos de salida

| Código | Significado |
|--------|-------------|
| `0` | ok: borrador y decisiones escritos |
| `2` | error de uso / entrada (falta un argumento, `--from-fixture` con posicionales, fixture ilegible, formato distinto de `gtopt-stab-flat/1`) |
| `1` | fallo del flatten / la emisión (OMC u OMPython no disponibles, la librería no carga, la clase no instancia — el mensaje lleva la salida de OMC) |

Notas de comportamiento verificadas contra el código:

- `--model-name` fija solo el campo `model` del borrador y el nombre de
  los archivos de salida; el valor por omisión se deriva del
  `class_name`.
- Una conexión que toca un componente no mapeado no se transpila: su
  decisión queda en el `.decisions.json` (revisión asistida), no es un
  error silencioso ni una arista huérfana.
- El parser del flatten (`_omc.py::parse_flat_model`) es deliberadamente
  tolerante y se prueba con texto grabado, sin OMC.

- Este importador no valida el schema ni resuelve el borrador: la carga
  y la validación del `models.json` corresponden al consumidor
  (gtopt-stability).

## Pruebas

```bash
python -m pytest scripts/model_import/tests/
```
