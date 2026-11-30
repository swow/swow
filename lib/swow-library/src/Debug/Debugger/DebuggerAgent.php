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

namespace Swow\Debug\Debugger;

use Swow\Coroutine;
use Swow\Debug\Debugger\Agent\AuditLogger;
use Swow\Debug\Debugger\Agent\BreakpointBridge;
use Swow\Debug\Debugger\Agent\CoroutineInspector;
use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\Agent\Methods\ControlMethods;
use Swow\Debug\Debugger\Agent\Methods\InspectMethods;
use Swow\Debug\Debugger\Agent\Methods\RuntimeMethods;
use Swow\Debug\Debugger\Agent\Methods\SessionMethods;
use Swow\Debug\Debugger\Agent\Methods\SnapshotMethods;
use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\Agent\ValueRenderer;
use Swow\Debug\Debugger\Client\Repl;
use Swow\Debug\Debugger\Transport\InProcessClientConnection;
use Swow\Debug\Debugger\Transport\SwowTtyReplIo;
use Swow\Debug\Debugger\Transport\TcpTransport;
use Swow\Debug\Debugger\Transport\TransportInterface;
use Swow\Debug\Debugger\Transport\UnixSocketTransport;
use Swow\Watchdog;
use Throwable;
use WeakMap;

use function array_key_exists;
use function count;
use function function_exists;
use function gethostname;
use function getmypid;
use function is_array;
use function is_string;
use function json_decode;
use function json_encode;
use function max;
use function microtime;
use function posix_getppid;
use function sprintf;
use function strlen;
use function substr;
use function Swow\Debug\getThreadStatuses;
use function usleep;

use const JSON_ERROR_NONE;
use const JSON_INVALID_UTF8_SUBSTITUTE;
use const JSON_PARTIAL_OUTPUT_ON_ERROR;
use const JSON_PRESERVE_ZERO_FRACTION;
use const JSON_UNESCAPED_SLASHES;
use const JSON_UNESCAPED_UNICODE;
use const STDERR;

/**
 * SDB (Swow Debugger) agent: serves the debugger protocol from inside the process.
 *
 * The agent is a set of ordinary coroutines in the debugged process. While it handles a request
 * no other coroutine runs, so every response is a consistent view of the process. It keeps one
 * session per client connection; everything a session creates is released when it ends.
 *
 * Protocol: JSON-RPC 2.0, one JSON document per line, the same over every transport.
 * The first request must be `initialize`; see the methods registered in the Methods namespace.
 *
 * One agent serves one execution unit (a process, or a thread in ZTS builds), because coroutines
 * and Zend state belong to one thread. Clients aggregate units themselves (`sdb snapshot --all-units`).
 * After a fork, call restartAfterFork() in the child.
 */
final class DebuggerAgent
{
    public const PROTOCOL_VERSION = '1.0';
    public const PROTOCOL_MAJOR = 1;

    private static ?self $instance = null;

    /** @var array<string, callable(): mixed> */
    private static array $snapshotExtensions = [];

    private MethodRegistry $registry;

    private AuditLogger $audit;

    private ValueRenderer $renderer;

    private CoroutineInspector $inspector;

    private BreakpointBridge $breakpoints;

    /** @var WeakMap<Coroutine, true> */
    private WeakMap $agentCoroutines;

    /** @var array<string, Session> */
    private array $sessions = [];

    private int $sessionSequence = 0;

    private int $eventSequence = 0;

    private ?Coroutine $housekeeper = null;

    /** @var array<string, mixed> */
    private array $unit;

    /** last watchdog event delivered to subscribers */
    private int $watchdogSequence = 0;

    private function __construct(private DebuggerAgentConfig $config)
    {
        $this->agentCoroutines = new WeakMap();
        $this->audit = new AuditLogger($config->audit, $config->auditLogger);
        $this->renderer = new ValueRenderer($config->redact, $config->redactPatterns);
        $this->inspector = new CoroutineInspector($this);
        $this->breakpoints = new BreakpointBridge($this);
        $this->registry = new MethodRegistry();
        $this->unit = self::detectUnit($config);
        foreach ([SessionMethods::class, RuntimeMethods::class, SnapshotMethods::class, InspectMethods::class, ControlMethods::class] as $methods) {
            (new $methods($this))->register($this->registry);
        }
    }

    /**
     * Start the agent of this execution unit.
     *
     * The configuration is applied on top of the SWOW_SDB* environment variables
     * (environment wins), so deployments can narrow or disable it without code changes.
     *
     * A debugger must not take the service down: when an endpoint can not be created
     * (read-only directory, path too long, port in use...) the reason goes to STDERR and
     * null is returned, the application keeps starting.
     *
     * @return static|null null when disabled by configuration (SWOW_SDB=off) or when it failed to start
     */
    public static function start(?DebuggerAgentConfig $config = null): ?static
    {
        if (self::$instance !== null) {
            throw new DebuggerException('Debugger agent is already running');
        }
        $config = ($config ?? new DebuggerAgentConfig())->withEnvironment();
        if (!$config->enabled) {
            return null;
        }
        $agent = new self($config);
        self::$instance = $agent;
        try {
            $agent->startTransports();
        } catch (Throwable $throwable) {
            self::$instance = null;
            $agent->stopTransports();
            fwrite(STDERR, 'SDB failed to start: ' . $throwable->getMessage() . "\n");

            return null;
        }

        return $agent;
    }

    /**
     * Start the agent and an interactive console on this process' own terminal
     * (what Debugger::runOnTTY() used to do). The console uses the same REPL as `sdb repl`.
     */
    public static function startWithTty(?DebuggerAgentConfig $config = null): ?static
    {
        $agent = self::$instance ?? self::start($config);
        $agent?->openTty();

        return $agent;
    }

    /** Run the console on this process' terminal for an agent that is already running */
    public function openTty(): void
    {
        $this->runCoroutine(function (): void {
            (new Repl(new InProcessClientConnection($this, 'tty'), new SwowTtyReplIo(), inProcess: true))->run();
        });
    }

    public static function getInstance(): ?static
    {
        return self::$instance;
    }

    /** Stop the agent: close endpoints, end sessions (releasing their breakpoints and pauses) */
    public static function stop(): void
    {
        $agent = self::$instance;
        if ($agent === null) {
            return;
        }
        self::$instance = null;
        foreach ($agent->sessions as $session) {
            $agent->closeSession($session);
        }
        $agent->breakpoints->shutdown();
        $agent->stopTransports();
        $current = Coroutine::getCurrent();
        foreach ($agent->agentCoroutines as $coroutine => $_) {
            if ($coroutine !== $current && $coroutine->isExecuting()) {
                try {
                    $coroutine->kill();
                } catch (Throwable) {
                }
            }
        }
        $agent->audit->log('agent.stop', ['unit' => $agent->unit]);
    }

    /**
     * Re-create the endpoints in a forked child; the parent keeps its own.
     *
     * @param int|null $workerId worker number of the child, used in metadata and for TCP port offsets
     */
    public static function restartAfterFork(?int $workerId = null): void
    {
        $agent = self::$instance;
        if ($agent === null) {
            return;
        }
        if ($workerId !== null) {
            $agent->config->workerId = $workerId;
        }
        // sessions and coroutines of the parent are meaningless here
        $agent->sessions = [];
        $current = Coroutine::getCurrent();
        foreach ($agent->agentCoroutines as $coroutine => $_) {
            if ($coroutine !== $current && $coroutine->isExecuting()) {
                try {
                    $coroutine->kill();
                } catch (Throwable) {
                }
            }
        }
        $agent->agentCoroutines = new WeakMap();
        $agent->housekeeper = null;
        $agent->unit = self::detectUnit($agent->config);
        foreach ($agent->config->transports as $transport) {
            $transport->restartAfterFork($agent);
        }
        $agent->writeMetadata();
        $agent->audit->log('agent.start', ['unit' => $agent->unit, 'level' => $agent->config->level, 'transports' => $agent->describeTransports(), 'afterFork' => true]);
    }

    /**
     * Add a snapshot section provided by a framework adapter, e.g. "hyperf.pools".
     *
     * @param callable(): mixed|null $provider null removes the section
     */
    public static function registerSnapshotExtension(string $name, ?callable $provider): void
    {
        if ($provider === null) {
            unset(self::$snapshotExtensions[$name]);
        } else {
            self::$snapshotExtensions[$name] = $provider;
        }
    }

    /** @return array<string, callable(): mixed> */
    public static function getSnapshotExtensions(): array
    {
        return self::$snapshotExtensions;
    }

    /**
     * Add a breakpoint from code (not owned by a client session), see the breakpoint.set protocol method.
     *
     * @param array<string, mixed> $spec
     * @return array<string, mixed>
     */
    public static function addBreakpoint(array $spec): array
    {
        return self::requireInstance()->breakpoints->add(null, $spec);
    }

    /**
     * Add a breakpoint the way the old Debugger::breakOn() accepted it:
     * "file.php:12", "/path/to/file.php:12", "function", "Class::method" or "exception:ClassName".
     *
     * @return array<string, mixed>
     */
    public static function breakOn(string $point): array
    {
        return self::addBreakpoint(Repl::parseLocation($point));
    }

    /**
     * A breakpoint written in code (what Debugger::break() was).
     *
     * It pauses the current coroutine only when a client session at control level is connected,
     * otherwise it returns at once, so a forgotten call can not hang requests in production.
     */
    public static function breakHere(): void
    {
        $agent = self::$instance;
        if ($agent === null || !$agent->breakpoints->isAvailable()) {
            return;
        }
        $controller = null;
        foreach ($agent->sessions as $session) {
            if ($session->initialized && DebuggerLevel::allows($session->getLevel(), DebuggerLevel::CONTROL)) {
                $controller = $session;
                break;
            }
        }
        if ($controller === null) {
            return;
        }
        $agent->breakpoints->pause($controller, Coroutine::getCurrent(), null);
    }

    /** @return array{paused: bool, pausePending: bool, controlledBy: string|null} */
    public static function getCoroutineDebugState(Coroutine $coroutine): array
    {
        $agent = self::$instance;
        if ($agent === null) {
            return ['paused' => false, 'pausePending' => false, 'controlledBy' => null];
        }

        return $agent->breakpoints->getDebugState($coroutine);
    }

    private static function requireInstance(): static
    {
        return self::$instance ?? throw new DebuggerException('Debugger agent is not running');
    }

    public function getConfig(): DebuggerAgentConfig
    {
        return $this->config;
    }

    public function getRegistry(): MethodRegistry
    {
        return $this->registry;
    }

    public function getAudit(): AuditLogger
    {
        return $this->audit;
    }

    public function getRenderer(): ValueRenderer
    {
        return $this->renderer;
    }

    public function getInspector(): CoroutineInspector
    {
        return $this->inspector;
    }

    public function getBreakpoints(): BreakpointBridge
    {
        return $this->breakpoints;
    }

    /** @return array<string, mixed> pid, ppid, threadId, workerId, role, startedAt, hostname */
    public function getUnit(): array
    {
        return $this->unit;
    }

    /** @return array<int, array{type: string, address: string}> */
    public function describeTransports(): array
    {
        $transports = [];
        foreach ($this->config->transports as $transport) {
            $transports[] = $transport->describe();
        }

        return $transports;
    }

    /**
     * Run a coroutine that belongs to the agent: hidden from listings and snapshots,
     * refused by kill/pause, killed when the agent stops.
     */
    public function runCoroutine(callable $callable, mixed ...$arguments): Coroutine
    {
        $coroutine = new Coroutine($callable);
        // register before it runs, it may list coroutines before its first switch
        $this->agentCoroutines[$coroutine] = true;
        $this->getBreakpoints()->ignore($coroutine);
        $coroutine->resume(...$arguments);

        return $coroutine;
    }

    public function isAgentCoroutine(Coroutine $coroutine): bool
    {
        return isset($this->agentCoroutines[$coroutine]);
    }

    /** @return array<int, true> */
    public function getAgentCoroutineIds(): array
    {
        $ids = [];
        foreach ($this->agentCoroutines as $coroutine => $_) {
            $ids[$coroutine->getId()] = true;
        }

        return $ids;
    }

    /** @param callable(string $line, bool $droppable): bool $sender */
    public function openSession(string $transport, callable $sender): Session
    {
        if (count($this->sessions) >= $this->config->maxSessions) {
            throw new DebuggerException("Too many sessions (maxSessions={$this->config->maxSessions})", DebuggerException::TOO_MANY_SESSIONS, ['limit' => 'maxSessions']);
        }
        $id = sprintf('s-%d-%d', $this->unit['pid'], ++$this->sessionSequence);
        $session = new Session($id, $transport, $sender, $this->config->level, $this->config->requireElevation);
        $this->sessions[$id] = $session;

        return $session;
    }

    public function closeSession(Session $session): void
    {
        if (!isset($this->sessions[$session->id])) {
            return;
        }
        unset($this->sessions[$session->id]);
        $this->breakpoints->releaseSession($session);
        if ($session->initialized) {
            $this->audit->log('session.close', $session->describe() + [
                'durationSeconds' => microtime(true) - $session->openedAt,
                'methodCounts' => $session->methodCounts,
                'droppedEvents' => $session->droppedEvents,
            ]);
        }
    }

    public function getSession(string $id): ?Session
    {
        return $this->sessions[$id] ?? null;
    }

    /** @return array<string, Session> */
    public function getSessions(): array
    {
        return $this->sessions;
    }

    /** Handle one line from a client; returns the response line, or null for a notification */
    public function handleLine(Session $session, string $line): ?string
    {
        $message = json_decode($line, true);
        if (!is_array($message) || json_last_error() !== JSON_ERROR_NONE) {
            $error = new DebuggerException('Parse error: ' . json_last_error_msg(), DebuggerException::PARSE_ERROR);

            return self::encode(['jsonrpc' => '2.0', 'id' => null, 'error' => $error->toRpcError()]);
        }
        $response = $this->handleMessage($session, $message);

        return $response === null ? null : self::encode($response);
    }

    /**
     * @param array<mixed> $message a decoded JSON-RPC request
     * @return array<string, mixed>|null the response, null for notifications
     */
    public function handleMessage(Session $session, array $message): ?array
    {
        $isNotification = !array_key_exists('id', $message);
        $id = $message['id'] ?? null;
        try {
            if (($message['jsonrpc'] ?? null) !== '2.0' || !is_string($message['method'] ?? null)) {
                throw new DebuggerException('Invalid request: expected {"jsonrpc": "2.0", "method": <string>, ...}', DebuggerException::INVALID_REQUEST);
            }
            $method = $message['method'];
            $params = $message['params'] ?? [];
            if (!is_array($params)) {
                throw new DebuggerException('params must be an object', DebuggerException::INVALID_PARAMS);
            }
            if (!$session->initialized && $method !== 'initialize') {
                throw new DebuggerException('The first request must be initialize', DebuggerException::NOT_INITIALIZED);
            }
            $entry = $this->registry->get($method) ?? throw new DebuggerException("Method '{$method}' not found", DebuggerException::METHOD_NOT_FOUND);
            if ($entry['level'] !== null) {
                $this->requireLevel($session, $entry['level']);
            }
            $session->methodCounts[$method] = ($session->methodCounts[$method] ?? 0) + 1;
            if ($entry['level'] !== null && $entry['level'] !== DebuggerLevel::OBSERVE) {
                $this->audit->log('call', $session->describe() + ['method' => $method, 'params' => self::summarizeParams($params)]);
            }
            $result = ($entry['handler'])($session, $params);
            if ($isNotification) {
                return null;
            }

            return ['jsonrpc' => '2.0', 'id' => $id, 'result' => $result];
        } catch (DebuggerException $exception) {
            $error = $exception->toRpcError();
        } catch (Throwable $throwable) {
            $error = (new DebuggerException($throwable::class . ': ' . $throwable->getMessage(), DebuggerException::INTERNAL_ERROR))->toRpcError();
        }
        if ($isNotification) {
            return null;
        }

        return ['jsonrpc' => '2.0', 'id' => $id, 'error' => $error];
    }

    public function requireLevel(Session $session, string $level): void
    {
        $current = $session->getLevel();
        if (!DebuggerLevel::allows($current, $level)) {
            throw new DebuggerException(
                "Method requires level {$level} (current {$current}, ceiling {$session->ceiling})",
                DebuggerException::LEVEL_REQUIRED,
                ['required' => $level, 'current' => $current, 'ceiling' => $session->ceiling]
            );
        }
    }

    /**
     * Push an event: to $target only when given, otherwise to every session subscribed to the topic.
     *
     * @param array<string, mixed> $data
     */
    public function publish(string $topic, array $data, ?Session $target = null): void
    {
        $targets = $target !== null ? [$target] : $this->sessions;
        foreach ($targets as $session) {
            if (!$session->initialized || ($target === null && !$session->isSubscribed($topic))) {
                continue;
            }
            $params = ['topic' => $topic, 'seq' => ++$this->eventSequence, 'time' => microtime(true), 'data' => $data];
            if ($session->droppedEvents > 0) {
                $params['dropped'] = $session->droppedEvents;
            }
            if ($session->send(self::encode(['jsonrpc' => '2.0', 'method' => 'event', 'params' => $params]), true)) {
                $session->droppedEvents = 0;
            } else {
                $session->droppedEvents++;
            }
        }
    }

    /**
     * Keep a housekeeping coroutine while something expires or is watched:
     * elevation TTLs, pause leases, breakpoint expiry, watchdog event subscriptions.
     * It exits by itself when nothing needs it.
     */
    public function ensureHousekeeping(): void
    {
        if ($this->housekeeper !== null && $this->housekeeper->isExecuting()) {
            return;
        }
        $this->housekeeper = $this->runCoroutine(function (): void {
            while ($this->needsHousekeeping()) {
                usleep(500 * 1000);
                $this->housekeep();
            }
            $this->housekeeper = null;
        });
    }

    private function needsHousekeeping(): bool
    {
        if (self::$instance !== $this) {
            return false;
        }
        if ($this->breakpoints->hasExpiringItems()) {
            return true;
        }
        foreach ($this->sessions as $session) {
            if ($session->elevationExpiresAt !== null || $session->isSubscribed('watchdog.event')) {
                return true;
            }
            foreach ($session->pausedCoroutines as $expiresAt) {
                if ($expiresAt !== null) {
                    return true;
                }
            }
            foreach ($session->breakpoints as $expiresAt) {
                if ($expiresAt !== null) {
                    return true;
                }
            }
        }

        return false;
    }

    private function housekeep(): void
    {
        $now = microtime(true);
        foreach ($this->sessions as $session) {
            if ($session->elevationExpiresAt !== null && $session->elevationExpiresAt <= $now) {
                $session->dropElevation();
                $this->audit->log('session.elevationExpired', $session->describe());
                if (!DebuggerLevel::allows($session->getLevel(), DebuggerLevel::CONTROL)) {
                    $this->breakpoints->resumeAll($session, 'elevation.expired');
                }
                $this->publish('session.levelChanged', ['level' => $session->getLevel()], $session);
            }
            $this->breakpoints->expire($session, $now);
        }
        $this->breakpoints->expireAgentBreakpoints($now);
        $this->pollWatchdogEvents();
    }

    /** Forward new watchdog events to subscribers (the watchdog has no event hook for a second consumer) */
    public function pollWatchdogEvents(): void
    {
        if (!Watchdog::isRunning() || !function_exists('Swow\Debug\getThreadStatuses') || !method_exists(Watchdog::class, 'getRecentEvents')) {
            return;
        }
        foreach (Watchdog::getRecentEvents() as $event) {
            $sequence = (int) ($event['seq'] ?? 0);
            if ($sequence <= $this->watchdogSequence) {
                continue;
            }
            $this->watchdogSequence = $sequence;
            $this->publish('watchdog.event', $event);
        }
    }

    public function resetWatchdogSequence(): void
    {
        if (Watchdog::isRunning() && method_exists(Watchdog::class, 'getRecentEvents')) {
            foreach (Watchdog::getRecentEvents() as $event) {
                $this->watchdogSequence = max($this->watchdogSequence, (int) ($event['seq'] ?? 0));
            }
        }
    }

    /** JSON for the wire: never fails, invalid UTF-8 is substituted */
    public static function encode(mixed $value): string
    {
        $json = json_encode($value, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE | JSON_INVALID_UTF8_SUBSTITUTE | JSON_PRESERVE_ZERO_FRACTION | JSON_PARTIAL_OUTPUT_ON_ERROR);

        return $json === false ? '{"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Unable to encode the response","data":{"code":"InternalError"}}}' : $json;
    }

    /**
     * Parameters as written to the audit log, long values cut.
     *
     * @param array<mixed> $params
     * @return array<mixed>
     */
    private static function summarizeParams(array $params): array
    {
        $json = self::encode($params);
        if (strlen($json) <= 4096) {
            return $params;
        }

        return ['truncated' => substr($json, 0, 4096)];
    }

    private function startTransports(): void
    {
        foreach ($this->config->transports as $transport) {
            if (!$transport instanceof TransportInterface) {
                throw new DebuggerException('Transports must implement ' . TransportInterface::class, DebuggerException::INVALID_PARAMS);
            }
            $transport->start($this);
        }
        $this->writeMetadata();
        $this->audit->log('agent.start', ['unit' => $this->unit, 'level' => $this->config->level, 'requireElevation' => $this->config->requireElevation, 'transports' => $this->describeTransports()]);
    }

    private function stopTransports(): void
    {
        foreach ($this->config->transports as $transport) {
            try {
                $transport->stop();
            } catch (Throwable) {
            }
        }
    }

    private function writeMetadata(): void
    {
        $metadata = $this->unit + [
            'protocolVersion' => self::PROTOCOL_VERSION,
            'level' => $this->config->level,
            'requireElevation' => $this->config->requireElevation,
            'transports' => $this->describeTransports(),
        ];
        // one record per unit: written next to the Unix socket, or by the first TCP endpoint when there is none
        $recorder = null;
        foreach ($this->config->transports as $transport) {
            if ($transport instanceof UnixSocketTransport) {
                $recorder = $transport;
                break;
            }
            if ($recorder === null && $transport instanceof TcpTransport) {
                $recorder = $transport;
            }
        }
        $recorder?->writeMetadata($this, $metadata);
    }

    /** @return array<string, mixed> */
    private static function detectUnit(DebuggerAgentConfig $config): array
    {
        $threadId = 0;
        if (function_exists('Swow\Debug\getThreadStatuses')) {
            foreach (getThreadStatuses() as $status) {
                if (!empty($status['isCurrent'])) {
                    $threadId = (int) $status['threadId'];
                    break;
                }
            }
        }

        return [
            'pid' => getmypid(),
            'ppid' => function_exists('posix_getppid') ? posix_getppid() : null,
            'threadId' => $threadId,
            'workerId' => $config->workerId,
            'role' => $config->role,
            'startedAt' => microtime(true),
            'hostname' => gethostname() ?: null,
        ];
    }
}
