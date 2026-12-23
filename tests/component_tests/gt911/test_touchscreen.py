"""Validate GT911 sleep against each chip's GPIO capabilities."""

import pytest

from esphome import config_validation as cv
from esphome.components.const import CONF_HOLD_STATE
from esphome.components.esp32.const import KEY_VARIANT, VARIANT_ESP32, VARIANT_ESP32S3
from esphome.components.gt911.touchscreen import CONF_AUTO_SLEEP, validate_auto_sleep
from esphome.const import (
    CONF_INTERRUPT_PIN,
    CONF_INVERTED,
    CONF_MODE,
    CONF_NUMBER,
    CONF_OPEN_DRAIN,
    CONF_OUTPUT,
    PlatformFramework,
)
from esphome.core import CORE
from tests.component_tests.types import SetCoreConfigCallable


@pytest.mark.parametrize(
    ("variant", "number"), [(VARIANT_ESP32, 20), (VARIANT_ESP32S3, 47)]
)
def test_auto_sleep_hold_support(
    set_core_config: SetCoreConfigCallable, variant: str, number: int
) -> None:
    set_core_config(PlatformFramework.ESP32_IDF, platform_data={KEY_VARIANT: variant})
    CORE.loaded_integrations.add("deep_sleep")
    pin = {
        CONF_NUMBER: number,
        CONF_INVERTED: False,
        CONF_HOLD_STATE: False,
        CONF_MODE: {CONF_OUTPUT: True, CONF_OPEN_DRAIN: False},
    }
    config = {CONF_AUTO_SLEEP: True, CONF_INTERRUPT_PIN: pin}
    if variant == VARIANT_ESP32:
        with pytest.raises(cv.Invalid, match="GPIO20 has no hold function"):
            validate_auto_sleep(config)
    else:
        validate_auto_sleep(config)
        assert pin[CONF_HOLD_STATE] is False
