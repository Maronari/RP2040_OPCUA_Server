#!/usr/bin/env python3
"""Host regression checks for the bounded live NodeSet exporter."""

import asyncio
import unittest

from asyncua import ua
from asyncua.common.node import Node

import export_nodeset
from export_nodeset import CachedExportNode, CachedXmlExporter


def data_value(value):
    return ua.DataValue(ua.Variant(value))


class FakeServer:
    async def get_namespace_array(self):
        return ["http://opcfoundation.org/UA/", "urn:test:device"]


class ExportNodeCacheTests(unittest.TestCase):
    def test_missing_inapplicable_attribute_uses_ua_status(self):
        async def exercise():
            source = Node(object(), ua.NodeId("Device", 1))
            attributes = {
                ua.AttributeIds.NodeClass: data_value(ua.NodeClass.Object),
                ua.AttributeIds.BrowseName: data_value(ua.QualifiedName("Device", 1)),
                ua.AttributeIds.DisplayName: data_value(ua.LocalizedText("Device", "en-US")),
                ua.AttributeIds.Description: data_value(ua.LocalizedText("", "en-US")),
                ua.AttributeIds.EventNotifier: data_value(0),
            }
            cached = CachedExportNode(source, attributes, [])

            with self.assertRaises(ua.UaStatusCodeError):
                await cached.read_data_type()

            exporter = CachedXmlExporter(FakeServer(), export_values=False)
            await exporter.build_etree([cached])

        asyncio.run(exercise())


class ExplicitCertificateUriTests(unittest.TestCase):
    """An explicit --client-cert supplies the session ApplicationUri (v0.6.1 match rule)."""

    @staticmethod
    def certificate(uri):
        import datetime

        from cryptography import x509
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import ec
        from cryptography.x509.oid import NameOID

        key = ec.generate_private_key(ec.SECP256R1())
        name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "export-nodeset test")])
        now = datetime.datetime.now(datetime.timezone.utc)
        builder = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
                   .public_key(key.public_key()).serial_number(1)
                   .not_valid_before(now).not_valid_after(now + datetime.timedelta(days=1)))
        if uri is not None:
            builder = builder.add_extension(
                x509.SubjectAlternativeName([x509.UniformResourceIdentifier(uri)]), critical=False)
        return builder.sign(key, hashes.SHA256()).public_bytes(serialization.Encoding.DER)

    def configure(self, uri):
        import pathlib
        import tempfile
        import types

        class FakeClient:
            application_uri = "unset"

            async def set_security(self, *args, **kwargs):
                pass

        with tempfile.TemporaryDirectory() as directory:
            cert = pathlib.Path(directory) / "client_cert.der"
            cert.write_bytes(self.certificate(uri))
            key = pathlib.Path(directory) / "client_key.pem"
            key.write_bytes(b"not read by the fake client")
            args = types.SimpleNamespace(
                username="admin", client_cert=str(cert), client_key=str(key), server_cert=str(cert),
                no_auto_client_cert=True, security_policy="Basic256Sha256", security_mode="SignAndEncrypt")
            client = FakeClient()
            asyncio.run(export_nodeset.configure_client_security(client, args))
            return client.application_uri

    def test_certificate_uri_is_used(self):
        uri = "urn:example.org:FreeOpcUa:opcua-asyncio"
        self.assertEqual(self.configure(uri), uri)

    def test_certificate_without_uri_is_refused(self):
        with self.assertRaises(ValueError):
            self.configure(None)


if __name__ == "__main__":
    unittest.main()
