# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PDF-table builder for the IEEE DataPort LNG tube-trailer case
(DOI 10.21227/zda8-j670, CC BY 4.0).

``DataGTT.pdf`` (B. Li, Tsinghua; TSG 2022) holds every parameter of the
33-bus integrated power-gas distribution system as printed tables.  This
package parses them deterministically with ``pdftotext -layout`` (the PDF
has a text layer, unlike the raster screenshots read by
``leap2gtopt.pdf_tables``) and writes ``cases/lng_trailer_pgds33/``.

The PDF is dataset content and is *not* part of the repository: pass its
path on the command line.  The dataset is CC BY 4.0
(https://creativecommons.org/licenses/by/4.0/); the generated JSON is a
small derived numeric table, cited in the case README together with the
modelling simplifications (fixed LNG tanks instead of trailer routing,
one-way capacity gas pipes, declared synthetic ratings/costs).
"""
