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

use ArrayObject;
use LogicException;
use PHPUnit\Framework\Attributes\CoversClass;
use PHPUnit\Framework\TestCase;
use Swow\Coroutine;
use Swow\Debug\Debugger\Agent\BreakpointBridge;
use Swow\Debug\Debugger\Client\ClientException;
use Swow\Debug\Debugger\Client\StreamClientConnection;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerAgentConfig;
use Swow\Debug\Debugger\DebuggerLevel;
use Swow\Debug\Debugger\Transport\TcpTransport;
use Swow\Socket;
use Swow\Stream\EofStream;
use Throwable;

use function array_column;
use function class_exists;
use function file;
use function getmypid;
use function is_dir;
use function rmdir;
use function str_contains;
use function sys_get_temp_dir;
use function usleep;

/**
 * End-to-end breakpoint behaviour through the protocol, against the native engine.
 *
 * @internal
 */
#[CoversClass(BreakpointBridge::class)]
#[CoversClass(DebuggerAgent::class)]
final class DebuggerBreakpointTest extends TestCase
{
    /** @var Coroutine[] */
    private array $coroutines = [];

    /** @var StreamClientConnection[] */
    private array $connections = [];

    private ?EofStream $server = null;

    protected function setUp(): void
    {
        $engine = BreakpointBridge::ENGINE_CLASS;
        if (!class_exists($engine)) {
            $this->markTestSkipped('The breakpoint engine is not built in');
        }
        $status = $engine::getStatus();
        if (!$status['available']) {
            $this->markTestSkipped('The breakpoint engine is unavailable: ' . $status['reason']);
        }
    }

    protected function tearDown(): void
    {
        foreach ($this->connections as $connection) {
            $connection->close();
        }
        // closing the sessions resumes what they paused, so the coroutines can be killed afterwards
        DebuggerAgent::stop();
        foreach ($this->coroutines as $coroutine) {
            if ($coroutine->isExecuting()) {
                $coroutine->kill();
            }
        }
        $this->server?->close();
        DebuggerAgent::registerSnapshotExtension('breakpoint-test', null);
        if (is_dir(self::directory())) {
            @rmdir(self::directory());
        }
    }

    /** Endpoint directory of these tests, so the unit record of the TCP endpoint stays out of the shared one */
    private static function directory(): string
    {
        return sys_get_temp_dir() . '/sdbbp-' . getmypid();
    }

    private function connect(string $level = DebuggerLevel::CONTROL): StreamClientConnection
    {
        // TCP keeps the test independent of Unix sockets (Windows); port 0 picks a free port
        $agent = DebuggerAgent::getInstance() ?? DebuggerAgent::start(new DebuggerAgentConfig(level: $level, transports: [new TcpTransport('127.0.0.1', 0, self::directory())], audit: false));
        $this->assertNotNull($agent);
        $connection = new StreamClientConnection('tcp://' . $agent->getConfig()->transports[0]->describe()['address'], 10);
        $connection->initialize(['client' => ['name' => 'phpunit']]);

        return $this->connections[] = $connection;
    }

    private function spawn(callable $callable, mixed ...$arguments): Coroutine
    {
        return $this->coroutines[] = Coroutine::run($callable, ...$arguments);
    }

    /** @return array<string, mixed> data of the next event of the topic */
    private function waitFor(StreamClientConnection $connection, string $topic, float $timeout = 5): array
    {
        $skipped = [];
        while (($event = $connection->waitEvent($timeout)) !== null) {
            if ($event['topic'] === $topic) {
                return $event['data'];
            }
            $skipped[] = $event['topic'];
        }
        $this->fail("No {$topic} event, got: " . ($skipped ? implode(', ', $skipped) : 'nothing'));
    }

    /** The line holding a "@bp:<name>" marker in this file */
    private static function lineOf(string $name): int
    {
        foreach (file(__FILE__) as $index => $line) {
            if (str_contains($line, "@bp:{$name}\n") || str_contains($line, "@bp:{$name}\r")) {
                return $index + 1;
            }
        }
        throw new LogicException("No marker {$name}");
    }

    public static function handleRequest(string $request): string
    {
        // two statements on purpose: the breakpoint line must see $request but not $response yet
        $response = 'handled ' . $request; // @bp:handle

        return trim($response);
    }

    public static function stepOuter(int $a): int
    {
        $b = self::stepInner($a); // @bp:step-call
        return $b + 1; // @bp:step-after
    }

    public static function stepInner(int $a): int
    {
        $c = $a * 2; // @bp:step-inner-first

        return max(0, $c); // @bp:step-inner-return
    }

    public static function loop(int $rounds): void
    {
        for ($i = 0; $i < $rounds; $i++) {
            usleep(1000); // @bp:loop
        }
    }

    /** A line-protocol server whose handler coroutines call handleRequest() */
    private function startServer(): int
    {
        $server = $this->server = new EofStream("\n", Socket::TYPE_TCP);
        $server->bind('127.0.0.1', 0)->listen();
        $this->spawn(function () use ($server): void {
            // accept() throws once tearDown() closes the server
            try {
                while ($server->isAvailable()) {
                    $connection = $server->accept();
                    $this->spawn(static function () use ($connection): void {
                        $connection->sendMessage(self::handleRequest($connection->recvMessageString()));
                        $connection->close();
                    });
                }
            } catch (Throwable) {
            }
        });

        return $server->getSockPort();
    }

    /** Send one request from its own coroutine; the response lands in $responses[$request] */
    private function request(int $port, string $request, ArrayObject $responses): void
    {
        $this->spawn(static function () use ($port, $request, $responses): void {
            $client = new EofStream("\n", Socket::TYPE_TCP);
            $client->connect('127.0.0.1', $port);
            $client->sendMessage($request);
            $responses[$request] = $client->recvMessageString(10000);
            $client->close();
        });
    }

    private static function waitUntil(callable $condition, int $timeoutMs = 5000): bool
    {
        for ($waited = 0; $waited < $timeoutMs; $waited += 10) {
            if ($condition()) {
                return true;
            }
            usleep(10000);
        }

        return $condition();
    }

    public function testConditionalLineBreakpointPausesOnlyTheHittingCoroutine(): void
    {
        $connection = $this->connect();
        $port = $this->startServer();
        $set = $connection->call('breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('handle'), 'condition' => '$request === "slow"']);
        $this->assertTrue($set['verified']);

        $responses = new ArrayObject();
        $this->request($port, 'slow', $responses);
        $paused = $this->waitFor($connection, 'coroutine.paused');
        $this->assertSame('breakpoint', $paused['reason']);
        $this->assertSame('line', $paused['kind']);
        $this->assertSame($set['breakpointId'], $paused['breakpointId']);
        $this->assertSame(self::lineOf('handle'), $paused['frame']['line']);
        $coroutineId = $paused['coroutineId'];

        // other requests keep being served while one handler is paused
        $this->request($port, 'fast', $responses);
        $this->assertTrue(self::waitUntil(static fn(): bool => isset($responses['fast'])));
        $this->assertSame('handled fast', $responses['fast']);
        $this->assertFalse(isset($responses['slow']));
        $this->assertTrue($connection->call('coroutine.get', ['id' => $coroutineId])['debug']['paused']);

        // frame 0 is the business frame, and its variables come without the eval() fallback
        $frames = $connection->call('coroutine.frames', ['id' => $coroutineId])['frames'];
        $this->assertSame(self::class . '::handleRequest', $frames[0]['function']);
        $this->assertSame(self::lineOf('handle'), $frames[0]['line']);
        $variables = $connection->call('frame.variables', ['coroutineId' => $coroutineId, 'frame' => 0])['value'];
        $this->assertSame([['name' => 'request', 'value' => ['type' => 'string', 'value' => 'slow', 'length' => 4]]], $variables['children']);

        $this->assertTrue($connection->call('coroutine.resume', ['id' => $coroutineId])['resumed']);
        $this->assertTrue(self::waitUntil(static fn(): bool => isset($responses['slow'])));
        $this->assertSame('handled slow', $responses['slow']);
    }

    public function testLogPointsAndHitConditions(): void
    {
        $connection = $this->connect();
        $connection->call('breakpoint.set', [
            'file' => __FILE__, 'line' => self::lineOf('handle'),
            'action' => 'log', 'log' => ['template' => 'request={$request}'],
        ]);
        $connection->call('breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('step-inner-first'), 'hitCondition' => '>=3']);
        $this->assertSame('handled a', self::handleRequest('a'));
        $log = $this->waitFor($connection, 'logpoint');
        $this->assertSame('log', $log['reason']);
        $this->assertSame('request=a', $log['message']);

        // a condition the engine can not evaluate is reported instead of pausing
        $connection->call('breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('step-inner-return'), 'condition' => '$missing->field > 1']);

        $hits = [];
        $worker = $this->spawn(static function () use (&$hits): void {
            for ($i = 1; $i <= 3; $i++) {
                $hits[] = self::stepInner($i);
            }
        });
        $error = $this->waitFor($connection, 'breakpoint.error');
        $this->assertNotEmpty($error['error']);
        // the first two calls passed the hit condition, the third one pauses
        $paused = $this->waitFor($connection, 'coroutine.paused');
        $this->assertSame(3, $paused['hitCount']);
        $this->assertSame($worker->getId(), $paused['coroutineId']);
        $connection->call('coroutine.resume', ['id' => $worker->getId()]);
        $this->assertTrue(self::waitUntil(static fn(): bool => !$worker->isExecuting()));
        $this->assertSame([2, 4, 6], $hits);
    }

    public function testStepIntoOverAndOut(): void
    {
        $connection = $this->connect();
        $connection->call('breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('step-call')]);
        $result = null;
        $worker = $this->spawn(static function () use (&$result): void {
            $result = self::stepOuter(5);
        });
        $paused = $this->waitFor($connection, 'coroutine.paused');
        $this->assertSame(self::lineOf('step-call'), $paused['frame']['line']);

        $steps = [];
        foreach (['into', 'over', 'out', 'over'] as $kind) {
            $this->assertTrue($connection->call('coroutine.step', ['id' => $worker->getId(), 'kind' => $kind])['stepping']);
            $paused = $this->waitFor($connection, 'coroutine.paused');
            $this->assertSame('step', $paused['reason']);
            $this->assertNull($paused['breakpointId']);
            $steps[] = [$kind, $paused['frame']['function'], $paused['frame']['line']];
        }
        $outer = self::class . '::stepOuter';
        $inner = self::class . '::stepInner';
        $this->assertSame(['into', $inner, self::lineOf('step-inner-first')], $steps[0]);
        $this->assertSame(['over', $inner, self::lineOf('step-inner-return')], $steps[1]);
        // stepping out stops in the caller, at the rest of the call statement or the next one
        $this->assertSame($outer, $steps[2][1]);
        $this->assertContains($steps[2][2], [self::lineOf('step-call'), self::lineOf('step-after')]);
        $this->assertSame(['over', $outer, self::lineOf('step-after')], $steps[3]);

        $connection->call('coroutine.resume', ['id' => $worker->getId()]);
        $this->assertTrue(self::waitUntil(static function () use (&$result): bool {
            return $result !== null;
        }));
        $this->assertSame(11, $result);
    }

    public function testEngineWarningsReachTheClient(): void
    {
        $connection = $this->connect();
        // e.g. the opcache optimizer: on unless the process runs with opcache.optimization_level=0
        $warning = (BreakpointBridge::ENGINE_CLASS)::getStatus()['warning'];
        $expected = $warning === null ? [] : [$warning];
        $this->assertSame($expected, $connection->getInitializeResult()['warnings']);
        $this->assertSame($expected, $connection->call('snapshot.get')['units'][0]['warnings']);
    }

    public function testPauseAndResumeACoroutine(): void
    {
        $connection = $this->connect();
        $worker = $this->spawn(static fn() => self::loop(100000));
        $pause = $connection->call('coroutine.pause', ['id' => $worker->getId()]);
        $this->assertTrue($pause['paused'] || $pause['pausePending']);
        $paused = $this->waitFor($connection, 'coroutine.paused');
        $this->assertSame('pause', $paused['reason']);
        $this->assertSame($worker->getId(), $paused['coroutineId']);
        $this->assertSame(self::class . '::loop', $paused['frame']['function']);
        // the engine stops after the internal call it was waiting in (usleep): frame 0 is the business frame again;
        // where exactly depends on the PHP version (8.4+: that call's line, 8.2/8.3: the next interrupt check)
        $frames = $connection->call('coroutine.frames', ['id' => $worker->getId()])['frames'];
        $this->assertSame(self::class . '::loop', $frames[0]['function']);
        $this->assertFalse($frames[0]['internal']);
        $this->assertTrue($connection->call('coroutine.resume', ['id' => $worker->getId()])['resumed']);
        $this->assertFalse($connection->call('coroutine.get', ['id' => $worker->getId()])['debug']['paused']);
    }

    public function testClosingTheSessionResumesWhatItPaused(): void
    {
        $observer = $this->connect();
        $connection = $this->connect();
        $connection->call('breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('handle')]);
        $response = null;
        $worker = $this->spawn(static function () use (&$response): void {
            $response = self::handleRequest('x');
        });
        $this->waitFor($connection, 'coroutine.paused');
        $this->assertTrue($observer->call('coroutine.get', ['id' => $worker->getId()])['debug']['paused']);

        $connection->close();
        $this->assertTrue(self::waitUntil(static function () use (&$response): bool {
            return $response !== null;
        }));
        $this->assertSame('handled x', $response);
        // its breakpoints are gone as well
        $this->assertSame([], $observer->call('breakpoint.list')['items']);
    }

    public function testObserveCanNotControl(): void
    {
        $connection = $this->connect(DebuggerLevel::OBSERVE);
        $worker = $this->spawn(static fn() => self::loop(100000));
        foreach ([
            ['coroutine.pause', ['id' => $worker->getId()]],
            ['coroutine.resume', ['id' => $worker->getId()]],
            ['coroutine.step', ['id' => $worker->getId(), 'kind' => 'over']],
            ['breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('loop')]],
            ['breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('loop'), 'action' => 'log', 'log' => ['template' => 'x']]],
        ] as [$method, $params]) {
            try {
                $connection->call($method, $params);
                $this->fail("{$method} must be refused at level observe");
            } catch (ClientException $exception) {
                $this->assertContains($exception->getErrorCode(), ['LevelRequired', 'LevelCeiling'], $method);
            }
        }
        $this->assertFalse($connection->call('coroutine.get', ['id' => $worker->getId()])['debug']['paused']);
    }

    public function testDebuggerCoroutinesDoNotStopAtBreakpoints(): void
    {
        $connection = $this->connect();
        // a snapshot extension runs in the coroutine of the session; pausing it would hang the session
        DebuggerAgent::registerSnapshotExtension('breakpoint-test', static fn(): string => self::handleRequest('snapshot'));
        $connection->call('breakpoint.set', ['file' => __FILE__, 'line' => self::lineOf('handle')]);
        $snapshot = $connection->call('snapshot.get');
        $this->assertSame('handled snapshot', $snapshot['units'][0]['extensions']['breakpoint-test']);
        $this->assertSame([], array_column($connection->takeEvents(), 'topic'));
    }
}
