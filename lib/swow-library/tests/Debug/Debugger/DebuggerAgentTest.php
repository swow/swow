<?php

/**
 * This file is part of Swow
 *
 * @link    https://github.com/swow/swow
 * @contact twosee <twosee@php.net>
 *
 * For the full copyright and license information,
 * please view the LICENSE file that was distributed with this source code
 */

declare(strict_types=1);

namespace Swow\Tests\Debug\Debugger;

use PHPUnit\Framework\Attributes\CoversClass;
use PHPUnit\Framework\TestCase;
use Swow\Channel;
use Swow\Coroutine;
use Swow\Debug\Debugger\Agent\BreakpointBridge;
use Swow\Debug\Debugger\Agent\CoroutineInspector;
use Swow\Debug\Debugger\Agent\SnapshotBuilder;
use Swow\Debug\Debugger\Client\ClientException;
use Swow\Debug\Debugger\Client\Endpoints;
use Swow\Debug\Debugger\Client\StreamClientConnection;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerAgentConfig;
use Swow\Debug\Debugger\DebuggerLevel;
use Swow\Debug\Debugger\Transport\TcpTransport;
use Swow\Debug\Debugger\Transport\UnixSocketTransport;
use Swow\Socket;

use function class_exists;
use function fgets;
use function file_exists;
use function fwrite;
use function getmypid;
use function json_decode;
use function json_encode;
use function rmdir;
use function stream_socket_client;

/** @internal */
#[CoversClass(DebuggerAgent::class)]
#[CoversClass(DebuggerAgentConfig::class)]
#[CoversClass(UnixSocketTransport::class)]
#[CoversClass(TcpTransport::class)]
#[CoversClass(SnapshotBuilder::class)]
#[CoversClass(CoroutineInspector::class)]
#[CoversClass(StreamClientConnection::class)]
#[CoversClass(Endpoints::class)]
final class DebuggerAgentTest extends TestCase
{
    /** short enough for sockaddr_un */
    private string $dir;

    /** @var Coroutine[] */
    private array $coroutines = [];

    protected function setUp(): void
    {
        $this->dir = '/tmp/sdbt-' . getmypid();
    }

    protected function tearDown(): void
    {
        foreach ($this->coroutines as $coroutine) {
            if ($coroutine->isExecuting()) {
                $coroutine->kill();
            }
        }
        DebuggerAgent::stop();
        if (file_exists($this->dir)) {
            @rmdir($this->dir);
        }
    }

    /** @param \Swow\Debug\Debugger\Transport\TransportInterface[] $transports */
    private function startAgent(string $level = DebuggerLevel::CONTROL, bool $requireElevation = false, array $transports = []): DebuggerAgent
    {
        $agent = DebuggerAgent::start(new DebuggerAgentConfig(
            level: $level,
            requireElevation: $requireElevation,
            transports: $transports ?: [
                // Windows has no Unix domain sockets, so the protocol tests run over loopback TCP there
                UnixSocketTransport::isSupported() ? new UnixSocketTransport($this->dir) : new TcpTransport('127.0.0.1', 0, $this->dir),
            ],
            audit: false,
        ));
        $this->assertNotNull($agent);

        return $agent;
    }

    private function unixTransport(DebuggerAgent $agent): UnixSocketTransport
    {
        $transport = $agent->getConfig()->transports[0];
        $this->assertInstanceOf(UnixSocketTransport::class, $transport);

        return $transport;
    }

    private function address(DebuggerAgent $agent): string
    {
        $transport = $agent->getConfig()->transports[0];

        return $transport instanceof UnixSocketTransport ? 'unix://' . $transport->getPath() : 'tcp://' . $transport->describe()['address'];
    }

    private function connect(DebuggerAgent $agent): StreamClientConnection
    {
        $connection = new StreamClientConnection($this->address($agent), 10);
        $connection->initialize(['client' => ['name' => 'phpunit']]);

        return $connection;
    }

    private function spawn(callable $callable): Coroutine
    {
        return $this->coroutines[] = Coroutine::run($callable);
    }

    public function testInitializeDescribesTheUnitAndListsCoroutines(): void
    {
        $agent = $this->startAgent();
        $units = Endpoints::listUnits($this->dir);
        $this->assertCount(1, $units);
        $this->assertTrue($units[0]['alive']);
        $this->assertSame(getmypid(), $units[0]['pid']);
        $this->assertSame($this->address($agent), Endpoints::resolve(null, null, null, $this->dir));

        $connection = $this->connect($agent);
        $initialize = $connection->getInitializeResult();
        $this->assertSame(DebuggerAgent::PROTOCOL_VERSION, $initialize['protocolVersion']);
        $this->assertSame(['current' => 'control', 'ceiling' => 'control', 'requireElevation' => false], $initialize['level']);
        $this->assertSame('observe', $initialize['methods']['coroutine.list']);
        $this->assertSame('control', $initialize['methods']['coroutine.evaluate']);

        $worker = $this->spawn(static function (): void {
            Coroutine::getCurrent()->setLabel('GET /users');
            (new Channel())->pop();
        });
        $list = $connection->call('coroutine.list', ['include' => ['topFrame']]);
        $ids = [];
        foreach ($list['items'] as $item) {
            $ids[$item['id']] = $item;
        }
        $this->assertArrayHasKey($worker->getId(), $ids);
        $this->assertSame('GET /users', $ids[$worker->getId()]['label']);
        $this->assertSame('channel', $ids[$worker->getId()]['wait']['kind']);
        $this->assertSame('pop', $ids[$worker->getId()]['wait']['op']);
        $this->assertSame('Swow\Channel->pop', $ids[$worker->getId()]['topFrame']['function']);
        foreach ($agent->getAgentCoroutineIds() as $id => $_) {
            $this->assertArrayNotHasKey($id, $ids, 'agent coroutines are hidden');
        }
        $connection->close();
    }

    public function testLevelsAreEnforcedAndCanNotBeRaisedAboveTheCeiling(): void
    {
        $connection = $this->connect($this->startAgent(DebuggerLevel::OBSERVE));
        $this->assertNotEmpty($connection->call('coroutine.list')['items']);
        try {
            $connection->call('coroutine.execute', ['expression' => '1']);
            $this->fail('evaluation must need control');
        } catch (ClientException $exception) {
            $this->assertSame('LevelRequired', $exception->getErrorCode());
            $this->assertSame('control', $exception->getData()['required']);
        }
        try {
            $connection->call('session.elevate', ['level' => 'control', 'reason' => 'test']);
            $this->fail('elevation above the ceiling must fail');
        } catch (ClientException $exception) {
            $this->assertSame('LevelCeiling', $exception->getErrorCode());
        }
        $connection->close();
    }

    public function testRequireElevationStartsAtObserve(): void
    {
        $connection = $this->connect($this->startAgent(DebuggerLevel::CONTROL, true));
        $this->assertSame('observe', $connection->getInitializeResult()['level']['current']);
        try {
            $connection->call('coroutine.execute', ['expression' => '1']);
            $this->fail('evaluation must need an elevation');
        } catch (ClientException $exception) {
            $this->assertSame('LevelRequired', $exception->getErrorCode());
        }
        $elevated = $connection->call('session.elevate', ['level' => 'control', 'reason' => 'debug a test', 'ttlSeconds' => 60]);
        $this->assertSame('control', $elevated['level']);
        $this->assertSame(42, $connection->call('coroutine.execute', ['expression' => '21 * 2'])['value']['value']);
        $connection->close();
    }

    public function testVariablesEvaluationAndExecution(): void
    {
        $connection = $this->connect($this->startAgent());
        $worker = $this->spawn(static function (): void {
            $marker = 'swow-local';
            $password = 'hidden';
            Coroutine::yield();
        });
        $frames = $connection->call('coroutine.get', ['id' => $worker->getId()])['frames'];
        $this->assertSame('Swow\Coroutine::yield', $frames[0]['function']);
        $this->assertTrue($frames[0]['internal']);
        $this->assertFalse($frames[1]['internal']);
        $this->assertSame(__FILE__, $frames[1]['file']);

        $variables = $connection->call('frame.variables', ['coroutineId' => $worker->getId(), 'frame' => 1])['value'];
        $byName = [];
        foreach ($variables['children'] as $child) {
            $byName[$child['name']] = $child['value'];
        }
        $this->assertSame(['type' => 'string', 'value' => 'swow-local', 'length' => 10], $byName['marker']);
        $this->assertTrue($byName['password']['redacted']);

        $evaluated = $connection->call('coroutine.evaluate', ['id' => $worker->getId(), 'frame' => 1, 'expression' => '$marker', 'render' => ['style' => 'var_dump']]);
        $this->assertSame("string(10) \"swow-local\"\n", $evaluated['value']['value']);

        $executed = $connection->call('coroutine.execute', ['expression' => 'Swow\Coroutine::getCurrent()->getId()']);
        $this->assertNotSame($worker->getId(), $executed['value']['value']);
        try {
            $connection->call('coroutine.execute', ['expression' => 'throw new \RuntimeException("boom")']);
            $this->fail('a throwing expression must fail');
        } catch (ClientException $exception) {
            $this->assertSame('EvaluationFailed', $exception->getErrorCode());
            $this->assertSame('RuntimeException', $exception->getData()['exception']['class']);
        }
        $connection->close();
    }

    public function testProtocolErrors(): void
    {
        $agent = $this->startAgent();
        $stream = stream_socket_client($this->address($agent));
        $request = static function (string $line) use ($stream): array {
            fwrite($stream, $line . "\n");

            return json_decode((string) fgets($stream), true);
        };
        $this->assertSame('ParseError', $request('not json')['error']['data']['code']);
        $this->assertSame('NotInitialized', $request('{"jsonrpc":"2.0","id":1,"method":"coroutine.list"}')['error']['data']['code']);
        $this->assertSame('InvalidRequest', $request('{"id":2,"method":"initialize"}')['error']['data']['code']);
        $this->assertSame('ProtocolVersionMismatch', $request('{"jsonrpc":"2.0","id":3,"method":"initialize","params":{"protocolVersion":"2.0"}}')['error']['data']['code']);
        $this->assertSame(4, $request('{"jsonrpc":"2.0","id":4,"method":"initialize","params":{"protocolVersion":"1.0"}}')['id']);
        $this->assertSame('MethodNotFound', $request('{"jsonrpc":"2.0","id":5,"method":"nope"}')['error']['data']['code']);
        $this->assertSame('CoroutineNotFound', $request(json_encode(['jsonrpc' => '2.0', 'id' => 6, 'method' => 'coroutine.get', 'params' => ['id' => 999999999]]))['error']['data']['code']);
        $this->assertSame('InvalidParams', $request('{"jsonrpc":"2.0","id":7,"method":"coroutine.get","params":{"id":"x"}}')['error']['data']['code']);
    }

    public function testKillAndKillAllSpareTheDebugger(): void
    {
        $agent = $this->startAgent();
        $connection = $this->connect($agent);
        $first = $this->spawn(static function (): void {
            Coroutine::yield();
        });
        $second = $this->spawn(static function (): void {
            Coroutine::yield();
        });
        $result = $connection->call('coroutine.kill', ['ids' => [$first->getId(), 999999999]]);
        $this->assertSame([$first->getId()], $result['killed']);
        $this->assertSame([999999999], $result['missing']);
        $this->assertFalse($first->isExecuting());
        try {
            $connection->call('coroutine.kill', ['id' => (int) array_key_first($agent->getAgentCoroutineIds())]);
            $this->fail('agent coroutines can not be killed');
        } catch (ClientException $exception) {
            $this->assertSame('InvalidParams', $exception->getErrorCode());
        }
        $this->assertGreaterThanOrEqual(1, $connection->call('coroutine.killAll')['killed']);
        $this->assertFalse($second->isExecuting());
        // the agent still answers
        $this->assertArrayHasKey('items', $connection->call('coroutine.list'));
        $connection->close();
    }

    public function testSnapshotDescribesWaitsDownstreamsAndFindings(): void
    {
        $connection = $this->connect($this->startAgent());
        $server = (new Socket(Socket::TYPE_TCP))->bind('127.0.0.1', 0)->listen();
        $port = $server->getSockPort();
        $this->spawn(static function () use ($server): void {
            $connection = $server->accept();
            $connection->recvString();
        });
        $client = (new Socket(Socket::TYPE_TCP))->connect('127.0.0.1', $port);
        $client->setLabel('mysql:default');
        $this->spawn(static function () use ($client): void {
            $client->recvString();
        });
        $pool = (new Channel(1))->setLabel('pool:mysql');
        for ($i = 0; $i < 2; $i++) {
            $this->spawn(static function () use ($pool): void {
                $pool->pop();
            });
        }
        try {
            $snapshot = $connection->call('snapshot.get');
            $this->assertSame(SnapshotBuilder::SCHEMA, $snapshot['schema']);
            $unit = $snapshot['units'][0];
            $this->assertTrue($unit['responsive']);
            $this->assertTrue($unit['coverage']['waitReasons']);
            $this->assertNotEmpty($unit['coroutineGroups']);
            $this->assertNotEmpty($unit['waitEdges']);
            $nodes = [];
            foreach ($snapshot['graph']['nodes'] as $node) {
                $nodes[$node['id']] = $node;
            }
            $this->assertSame('label', $nodes['peer:mysql:default']['confidence']);
            $this->assertSame('listener', $nodes['listen:' . getmypid() . ":{$unit['unit']['threadId']}:127.0.0.1:{$port}"]['type']);
            $rules = [];
            foreach ($snapshot['graph']['findings'] as $finding) {
                $rules[$finding['rule']] = $finding;
            }
            $this->assertSame('pool:mysql', $rules['channel-consumers-starving']['subject']);
            foreach ($unit['resources'] as $resource) {
                $this->assertNotSame($connection->getAddress(), 'unix://' . ($resource['local'] ?? ''), 'the debugger endpoint is hidden');
            }
            $tight = $connection->call('snapshot.get', ['limits' => ['coroutines' => 1]]);
            $this->assertCount(1, $tight['units'][0]['coroutines']);
            $this->assertTrue($tight['units'][0]['truncated']);
        } finally {
            $client->close();
            $server->close();
        }
        $connection->close();
    }

    public function testBreakpointMethodsNeedTheEngine(): void
    {
        $engine = BreakpointBridge::ENGINE_CLASS;
        if (class_exists($engine) && $engine::getStatus()['available']) {
            $this->markTestSkipped('The breakpoint engine is available');
        }
        $connection = $this->connect($this->startAgent());
        $worker = $this->spawn(static function (): void {
            Coroutine::yield();
        });
        foreach ([
            ['coroutine.pause', ['id' => $worker->getId()]],
            ['breakpoint.set', ['kind' => 'line', 'file' => __FILE__, 'line' => 1]],
        ] as [$method, $params]) {
            try {
                $connection->call($method, $params);
                $this->fail("{$method} must need the engine");
            } catch (ClientException $exception) {
                $this->assertSame('EngineUnavailable', $exception->getErrorCode());
                // the client learns why: no engine in this build, JIT on, or an unsupported platform
                $this->assertContains($exception->getData()['cause'] ?? null, ['missing', 'jit', 'unsupported']);
                $this->assertNotEmpty($exception->getData()['reason']);
            }
        }
        $this->assertFalse($connection->call('breakpoint.list')['engine']['available']);
        $connection->close();
    }

    public function testTcpTransportAndMultipleSessions(): void
    {
        // without a Unix socket the TCP endpoint publishes the unit record, so clients find its address
        $agent = $this->startAgent(transports: [new TcpTransport('127.0.0.1', 0, $this->dir)]);
        $this->assertSame($this->address($agent), Endpoints::resolve(null, null, null, $this->dir));
        $first = $this->connect($agent);
        $second = $this->connect($agent);
        $this->assertNotSame($first->getInitializeResult()['sessionId'], $second->getInitializeResult()['sessionId']);
        $this->assertCount(2, $agent->getSessions());
        $first->close();
        $this->assertArrayHasKey('items', $second->call('coroutine.list'));
        $second->close();
    }

    public function testEnvironmentOverridesTheConfiguration(): void
    {
        $config = (new DebuggerAgentConfig())->withEnvironment([
            'SWOW_SDB' => 'observe',
            'SWOW_SDB_TRANSPORTS' => 'unix:/tmp/sdb-env,tcp://127.0.0.1:4000',
            'SWOW_SDB_REQUIRE_ELEVATION' => '1',
            'SWOW_SDB_PAUSE_LEASE' => '60',
        ]);
        $this->assertSame(DebuggerLevel::OBSERVE, $config->level);
        $this->assertTrue($config->requireElevation);
        $this->assertSame(60, $config->pauseLeaseSeconds);
        $this->assertInstanceOf(UnixSocketTransport::class, $config->transports[0]);
        $this->assertSame('/tmp/sdb-env', $config->transports[0]->getDirectory());
        $this->assertSame(['type' => 'tcp', 'address' => '127.0.0.1:4000'], $config->transports[1]->describe());
        // SWOW_SDB_DIR also moves the unit record of a TCP endpoint
        $tcp = (new DebuggerAgentConfig(transports: [new TcpTransport('127.0.0.1', 0)]))->withEnvironment(['SWOW_SDB_DIR' => '/tmp/sdb-dir'])->transports[0];
        $this->assertInstanceOf(TcpTransport::class, $tcp);
        $this->assertSame('/tmp/sdb-dir', $tcp->getDirectory());
        $this->assertFalse((new DebuggerAgentConfig())->withEnvironment(['SWOW_SDB' => 'off'])->enabled);
        $defaults = (new DebuggerAgentConfig())->withEnvironment([]);
        $this->assertSame(DebuggerLevel::CONTROL, $defaults->level);
        $this->assertCount(1, $defaults->transports);
        if (UnixSocketTransport::isSupported()) {
            $this->assertInstanceOf(UnixSocketTransport::class, $defaults->transports[0]);
        } else {
            // e.g. Windows: loopback only, on a port the system picks
            $this->assertInstanceOf(TcpTransport::class, $defaults->transports[0]);
            $this->assertSame(['type' => 'tcp', 'address' => '127.0.0.1:0'], $defaults->transports[0]->describe());
        }
    }

    public function testUnixSocketTransportFailsToStartWithoutUnixSockets(): void
    {
        if (UnixSocketTransport::isSupported()) {
            $this->markTestSkipped('Unix domain sockets are supported on this platform');
        }
        // start() reports the failure on STDERR and leaves the process running without SDB
        $agent = DebuggerAgent::start(new DebuggerAgentConfig(transports: [new UnixSocketTransport($this->dir)], audit: false));
        $this->assertNull($agent);
        $this->assertNull(DebuggerAgent::getInstance());
        $this->assertFileDoesNotExist($this->dir);
    }

    public function testStopRemovesTheEndpoint(): void
    {
        $agent = $this->startAgent();
        $this->assertCount(1, Endpoints::listUnits($this->dir));
        $path = UnixSocketTransport::isSupported() ? $this->unixTransport($agent)->getPath() : null;
        if ($path !== null) {
            $this->assertFileExists($path);
        }
        DebuggerAgent::stop();
        if ($path !== null) {
            $this->assertFileDoesNotExist($path);
        }
        $this->assertNull(DebuggerAgent::getInstance());
        $this->assertSame([], Endpoints::listUnits($this->dir));
    }
}
