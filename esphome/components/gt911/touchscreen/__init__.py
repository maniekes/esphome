import logging

from esphome import automation, pins
import esphome.codegen as cg
from esphome.components import i2c, touchscreen
from esphome.components.const import CONF_HOLD_STATE
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_INTERRUPT_PIN, CONF_INVERTED, CONF_RESET_PIN
from esphome.core import CORE
from esphome.types import ConfigType

from .. import gt911_ns

_LOGGER = logging.getLogger(__name__)
CONF_AUTO_SLEEP = "auto_sleep"

GT911ButtonListener = gt911_ns.class_("GT911ButtonListener")
GT911Touchscreen = gt911_ns.class_(
    "GT911Touchscreen",
    touchscreen.Touchscreen,
    i2c.I2CDevice,
)


def validate_auto_sleep(config: ConfigType) -> ConfigType:
    if not config[CONF_AUTO_SLEEP]:
        return config
    cv.only_on_esp32(config)
    cv.requires_component("deep_sleep")(config)
    if (pin := config.get(CONF_INTERRUPT_PIN)) is None:
        raise cv.Invalid("auto_sleep requires an interrupt_pin", [CONF_INTERRUPT_PIN])
    if (
        pins.PIN_SCHEMA_REGISTRY.get_key(pin) != CORE.target_platform
        or pin[CONF_INVERTED]
        or pin[CONF_HOLD_STATE]
    ):
        raise cv.Invalid(
            "auto_sleep requires a native, non-inverted interrupt_pin without hold_state",
            [CONF_INTERRUPT_PIN],
        )
    from esphome.components.esp32.gpio import validate_supports

    # Check the pad without enabling hold during normal GPIO setup.
    try:
        validate_supports({**pin, CONF_HOLD_STATE: True})
    except cv.Invalid as err:
        raise cv.Invalid(err.msg, [CONF_INTERRUPT_PIN]) from err
    return config


CONFIG_SCHEMA = cv.All(
    touchscreen.TOUCHSCREEN_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(GT911Touchscreen),
            cv.Optional(CONF_INTERRUPT_PIN): pins.gpio_output_pin_schema,
            cv.Optional(CONF_RESET_PIN): pins.gpio_output_pin_schema,
            cv.Optional(CONF_AUTO_SLEEP, default=False): cv.boolean,
        }
    ).extend(i2c.i2c_device_schema(0x5D)),
    validate_auto_sleep,
)

SleepAction = gt911_ns.class_("SleepAction", automation.Action)


@automation.register_action(
    "gt911.sleep",
    SleepAction,
    automation.maybe_simple_id(
        {
            cv.GenerateID(): cv.use_id(GT911Touchscreen),
        }
    ),
    synchronous=True,
)
async def gt911_sleep_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    parent = await cg.get_variable(config[CONF_ID])
    await cg.register_parented(var, parent)
    hub = next(
        item
        for item in CORE.config[touchscreen.DOMAIN]
        if item[CONF_ID] == config[CONF_ID]
    )
    if (pin := hub.get(CONF_INTERRUPT_PIN)) is None or pin[CONF_INVERTED]:
        _LOGGER.warning(
            "gt911.sleep on %s cannot guarantee INT low without a non-inverted interrupt_pin",
            config[CONF_ID],
        )
    elif not hub[CONF_AUTO_SLEEP] and CONF_RESET_PIN not in hub:
        cg.add(parent.set_wake_on_setup(True))
    return var


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await touchscreen.register_touchscreen(var, config)
    await i2c.register_i2c_device(var, config)
    if config[CONF_AUTO_SLEEP]:
        cg.add_define("USE_GPIO_HOLD")
        cg.add_define("USE_GT911_AUTO_SLEEP")
        cg.add(var.set_auto_sleep(True))

    await cg.add_pin(var.set_interrupt_pin, config.get(CONF_INTERRUPT_PIN))
    await cg.add_pin(var.set_reset_pin, config.get(CONF_RESET_PIN))
