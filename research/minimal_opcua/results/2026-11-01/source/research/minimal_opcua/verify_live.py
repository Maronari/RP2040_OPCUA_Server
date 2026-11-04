"""Assert the isolated firmware's live contract before any RTT measurement."""
import argparse
import asyncio
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'static/tools'))
import stage_config


async def verify(endpoint, output):
    stage_config.load_asyncua()
    from asyncua import Client, ua
    report = {'state': 'failed', 'endpoint': endpoint, 'checks': {}}
    clients = []
    try:
        endpoints = await Client(endpoint, timeout=5).connect_and_get_server_endpoints()
        assert endpoints and all(e.SecurityPolicyUri.endswith('#None') for e in endpoints)
        report['checks']['securityNoneOnly'] = True
        client = Client(endpoint, timeout=5)
        clients.append(client)
        await client.connect()
        benchmark = client.get_node('ns=1;s=Benchmark')
        node = client.get_node('ns=1;s=Benchmark.Value')
        children = await benchmark.get_children()
        assert [n.nodeid.to_string() for n in children] == ['ns=1;s=Benchmark.Value']
        application_objects = [n.nodeid.to_string() for n in await client.nodes.objects.get_children()
                               if n.nodeid.NamespaceIndex == 1]
        assert application_objects == ['ns=1;s=Benchmark'], application_objects
        dv = await node.read_data_value()
        assert dv.Value.VariantType == ua.VariantType.UInt32 and type(dv.Value.Value) is int
        original = dv.Value.Value
        report['checks']['singleRamUInt32'] = {'value': original, 'nodeId': node.nodeid.to_string()}
        try:
            await node.write_value(ua.Variant(original + 1, ua.VariantType.UInt32))
        except ua.UaStatusCodeError as exc:
            assert exc.code in (ua.StatusCodes.BadNotWritable, ua.StatusCodes.BadUserAccessDenied)
            report['checks']['writeRejected'] = ua.StatusCode(exc.code).name
        else:
            raise AssertionError('Value accepted Write')
        assert await node.read_value() == original
        params = ua.ReadParameters()
        item = ua.ReadValueId()
        item.NodeId = node.nodeid
        item.AttributeId = ua.AttributeIds.Value
        item.IndexRange = '0'
        params.NodesToRead = [item]
        response = await client.uaclient.read(params)
        report['checks']['scalarIndexRangeStatus'] = response[0].StatusCode.name
        assert response[0].StatusCode.value in (ua.StatusCodes.BadIndexRangeNoData,
                                               ua.StatusCodes.BadIndexRangeInvalid)
        report['checks']['scalarIndexRangeRejected'] = True
        missing = await client.get_node('ns=1;s=Device.Diagnostics.UptimeSec').read_data_value(raise_on_bad_status=False)
        assert missing.StatusCode.value == ua.StatusCodes.BadNodeIdUnknown
        report['checks']['productionDiagnosticAbsent'] = True
        report['observedFirmwareRevision'] = await client.get_node('ns=0;i=2264').read_value()
        for _ in range(3):
            other = Client(endpoint, timeout=5)
            clients.append(other)
            await other.connect()
        values = await asyncio.gather(*(c.get_node(node.nodeid).read_value() for c in clients))
        assert values == [original] * 4
        report['checks']['fourClientsRead'] = True
        fifth = Client(endpoint, timeout=5)
        try:
            await fifth.connect()
        except ua.UaStatusCodeError as exc:
            assert exc.code in (ua.StatusCodes.BadTcpServerTooBusy, ua.StatusCodes.BadTooManySessions,
                                ua.StatusCodes.BadOutOfMemory)
            report['checks']['fifthClientRejected'] = ua.StatusCode(exc.code).name
        except ConnectionResetError:
            report['checks']['fifthClientRejected'] = 'connection-reset-at-capacity'
        else:
            raise AssertionError('Fifth client was admitted')
        finally:
            try: await asyncio.wait_for(fifth.disconnect(), 5)
            except Exception: pass
        assert await asyncio.gather(*(c.get_node(node.nodeid).read_value() for c in clients)) == [original] * 4
        report['checks']['fourClientsHealthyAfterCapacityRefusal'] = True
        report['state'] = 'passed'
    except Exception as exc:
        report['error'] = type(exc).__name__ + ': ' + str(exc)[:240]
    finally:
        for client in reversed(clients):
            try: await asyncio.wait_for(client.disconnect(), 5)
            except Exception: pass
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(report, indent=2))
    return 0 if report['state'] == 'passed' else 1


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('endpoint')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    raise SystemExit(asyncio.run(verify(args.endpoint, args.output)))
