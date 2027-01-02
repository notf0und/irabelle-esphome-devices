"""Microphone for the voice assistant: silent until somebody speaks up (see gate.h)."""

import esphome.codegen as cg
from esphome.components import audio, microphone
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_MICROPHONE

AUTO_LOAD = ["microphone"]
CONF_LEVEL = "level"

SpeechGateMicrophone = cg.esphome_ns.namespace("speech_gate").class_(
    "SpeechGateMicrophone", microphone.Microphone, cg.Component
)


def _set_stream_limits(config):
    audio.set_stream_limits(
        min_bits_per_sample=16, max_bits_per_sample=16,
        min_channels=1, max_channels=1,
        min_sample_rate=16000, max_sample_rate=16000,
    )(config)
    return config


CONFIG_SCHEMA = cv.All(
    microphone.MICROPHONE_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(SpeechGateMicrophone),
            # 16 kHz, 16 bit, mono
            cv.Required(CONF_MICROPHONE): cv.use_id(microphone.Microphone),
            cv.Optional(CONF_LEVEL, default=900): cv.float_range(0, 32767),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _set_stream_limits,
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await microphone.register_microphone(var, config)
    cg.add(var.set_source(await cg.get_variable(config[CONF_MICROPHONE])))
    cg.add(var.set_level(config[CONF_LEVEL]))
