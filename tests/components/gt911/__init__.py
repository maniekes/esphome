import esphome.codegen as cg
from tests.testing_helpers import ComponentManifestOverride


def override_manifest(manifest: ComponentManifestOverride) -> None:
    # touchscreen.h includes display.h
    manifest.dependencies = manifest.dependencies + ["display"]

    async def to_code_testing(config):
        cg.add_define("USE_GT911_AUTO_SLEEP")

    manifest.to_code = to_code_testing
