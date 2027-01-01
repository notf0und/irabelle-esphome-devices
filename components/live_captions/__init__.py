"""On-screen text for the voice assistant (live request + word-by-word reply).

Header only: being a component puts live_captions.h ahead of the `globals:` that
use its classes. homeassistant-automation.yaml is the Home Assistant side.
"""

import esphome.config_validation as cv

CODEOWNERS = []
CONFIG_SCHEMA = cv.Schema({})


async def to_code(config):
    pass
