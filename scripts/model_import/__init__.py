# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""model_import: importador de modelos dinámicos (OpenIPSL/Dynawo) a models.json.

Slice 1 del pipeline de importación de modelos:
flatten de Modelica (OMC vía OMPython, lazy) -> mapeo
declarativo Modelica.Blocks -> kernels gtopt -> borrador ``models.json``
(formato ``gtopt-stab-models/1``) + lista de decisiones para la revisión
asistida.  Nada de semántica inventada: lo que no tiene kernel va a
Decisiones.
"""

__all__ = ["__version__"]
__version__ = "0.1.0"
