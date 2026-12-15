# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Storage volumes in another unit than CMD are rescaled to CMD at load.

plexos2gtopt models water volume in CMD (cumec-day = 86 400 m3; the
``flow_conversion_rate`` 1/24 of every reservoir, the $/CMD water
values).  The CEN PCP bundles use the PLEXOS "Volume" hydro model
(``t_unit`` 24 = ``CMD``); the CEN "Plan de Obras 2026" database
 uses the "Level" model, where the same unit id reads
``1000 m³``.  Its volumes were taken as CMD: every reservoir was 86.4x
too large for its inflows and turbine flows.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from plexos2gtopt.plexos_xml import load_xml

_TEMPLATE = """<?xml version="1.0" encoding="utf-8"?>
<MasterDataSet xmlns="http://tempuri.org/MasterDataSet.xsd">
  <t_unit><unit_id>24</unit_id><value>{volume}</value></t_unit>
  <t_unit><unit_id>46</unit_id><value>$/{volume}</value></t_unit>
  <t_unit><unit_id>25</unit_id><value>cumec</value></t_unit>
  <t_unit><unit_id>5</unit_id><value>m³</value></t_unit>
  <t_class><class_id>1</class_id><name>System</name></t_class>
  <t_class><class_id>8</class_id><name>Storage</name></t_class>
  <t_class><class_id>4</class_id><name>Fuel</name></t_class>
  <t_object><object_id>1</object_id><class_id>1</class_id><name>SYS</name></t_object>
  <t_object><object_id>2</object_id><class_id>8</class_id><name>Colbun</name></t_object>
  <t_object><object_id>3</object_id><class_id>4</class_id><name>Gas</name></t_object>
  <t_collection><collection_id>10</collection_id><parent_class_id>1</parent_class_id>
    <child_class_id>8</child_class_id><name>Storages</name></t_collection>
  <t_collection><collection_id>11</collection_id><parent_class_id>1</parent_class_id>
    <child_class_id>4</child_class_id><name>Fuels</name></t_collection>
  <t_membership><membership_id>1</membership_id><parent_class_id>1</parent_class_id>
    <parent_object_id>1</parent_object_id><collection_id>10</collection_id>
    <child_class_id>8</child_class_id><child_object_id>2</child_object_id></t_membership>
  <t_membership><membership_id>2</membership_id><parent_class_id>1</parent_class_id>
    <parent_object_id>1</parent_object_id><collection_id>11</collection_id>
    <child_class_id>4</child_class_id><child_object_id>3</child_object_id></t_membership>
  <t_property><property_id>644</property_id><collection_id>10</collection_id>
    <name>Max Volume</name><unit_id>24</unit_id></t_property>
  <t_property><property_id>1101</property_id><collection_id>10</collection_id>
    <name>Water Value</name><unit_id>46</unit_id></t_property>
  <t_property><property_id>700</property_id><collection_id>10</collection_id>
    <name>Natural Inflow</name><unit_id>25</unit_id></t_property>
  <t_property><property_id>800</property_id><collection_id>11</collection_id>
    <name>Max Offtake</name><unit_id>5</unit_id></t_property>
  <t_data><data_id>1</data_id><membership_id>1</membership_id>
    <property_id>644</property_id><value>1508269</value></t_data>
  <t_data><data_id>2</data_id><membership_id>1</membership_id>
    <property_id>1101</property_id><value>2</value></t_data>
  <t_data><data_id>3</data_id><membership_id>1</membership_id>
    <property_id>700</property_id><value>40</value></t_data>
  <t_data><data_id>4</data_id><membership_id>2</membership_id>
    <property_id>800</property_id><value>500</value></t_data>
</MasterDataSet>
"""


def _db(tmp_path: Path, volume: str) -> tuple[float, float, float, float]:
    path = tmp_path / "db.xml"
    path.write_text(_TEMPLATE.format(volume=volume), encoding="utf-8")
    db = load_xml(path)
    return (
        db.static_property("Storage", 2, "Max Volume"),
        db.static_property("Storage", 2, "Water Value"),
        db.static_property("Storage", 2, "Natural Inflow"),
        db.static_property("Fuel", 3, "Max Offtake"),
    )


def test_level_model_volumes_rescaled_to_cmd(tmp_path: Path) -> None:
    vmax, water_value, inflow, offtake = _db(tmp_path, "1000 m³")
    # 1 508 269 x 1000 m3 = 1508.3 hm3 = 17 456.8 CMD.
    assert vmax == pytest.approx(1508269 * 1000 / 86400)
    # $/1000 m3 -> $/CMD.
    assert water_value == pytest.approx(2 * 86.4)
    # Flows (cumec) and non-Storage volume units are untouched.
    assert inflow == 40.0
    assert offtake == 500.0


def test_cmd_volumes_unchanged(tmp_path: Path) -> None:
    vmax, water_value, _, _ = _db(tmp_path, "CMD")
    assert vmax == 1508269.0
    assert water_value == 2.0
