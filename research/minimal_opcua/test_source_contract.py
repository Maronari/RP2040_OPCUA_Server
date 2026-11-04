"""Fast source-level guards for the isolated minimal benchmark image."""
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parent


class MinimalImageContractTests(unittest.TestCase):
    def test_model_has_only_the_benchmark_application_nodes(self):
        source = (ROOT / "minimal_opcua.c").read_text(encoding="utf-8")
        self.assertIn('UA_NODEID_STRING(1, "Benchmark")', source)
        self.assertIn('UA_NODEID_STRING(1, "Benchmark.Value")', source)
        self.assertIn('UA_QUALIFIEDNAME(1, "Value")', source)
        self.assertIn("UA_TYPES[UA_TYPES_UINT32]", source)

    def test_value_callback_is_borrowed_internal_ram_without_driver_calls(self):
        source = (ROOT / "minimal_opcua.c").read_text(encoding="utf-8")
        begin = source.index("static UA_StatusCode benchmark_value_read")
        end = source.index("static UA_StatusCode add_benchmark_nodes", begin)
        callback = source[begin:end]
        self.assertIn("UA_VARIANT_DATA_NODELETE", callback)
        self.assertNotIn("w5x00_", callback)
        self.assertNotIn("psram_", callback)
        self.assertNotIn("spi_", callback)

    def test_cmake_excludes_production_application_and_services(self):
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertNotIn("add_subdirectory(${REPO_ROOT}/services", cmake)
        self.assertNotIn("add_subdirectory(${REPO_ROOT}/app", cmake)
        self.assertNotIn("nodesetinjector.c", cmake)


if __name__ == "__main__":
    unittest.main()
