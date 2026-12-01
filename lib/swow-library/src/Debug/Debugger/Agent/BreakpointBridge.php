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

namespace Swow\Debug\Debugger\Agent;

use Swow\Coroutine;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerException;
use Swow\Debug\Debugger\DebuggerLevel;
use Throwable;

use function array_key_exists;
use function class_exists;
use function count;
use function get_included_files;
use function in_array;
use function is_array;
use function is_int;
use function is_string;
use function microtime;
use function min;
use function str_ends_with;
use function str_starts_with;

/**
 * Adapter between the protocol and the native breakpoint engine (Swow\Debug\Breakpoints).
 *
 * The engine owns traps, pausing and stepping; this class owns who did what:
 *
 * | record                         | released when                                     |
 * | breakpoint id => session       | the session ends, or the breakpoint expires       |
 * | coroutine id => session        | resume, the session ends, or the pause lease ends |
 *
 * Pausing affects only the given coroutine: the engine yields it at the next statement
 * boundary and no one but resume() wakes it, while every other coroutine keeps running.
 * When the engine is missing or unusable, every method throws EngineUnavailable.
 */
final class BreakpointBridge
{
    public const ENGINE_CLASS = 'Swow\Debug\Breakpoints';

    /** @var array<int, string|null> engine breakpoint id => owner session id (null: added in code) */
    private array $owners = [];

    /** @var array<int, float|null> engine breakpoint id => expiry of agent-owned breakpoints */
    private array $agentBreakpoints = [];

    /** @var array<int, string> coroutine id => controlling session id */
    private array $controllers = [];

    private bool $handlerInstalled = false;

    public function __construct(private DebuggerAgent $agent)
    {
    }

    /**
     * Engine status plus why it is unusable:
     *
     * | cause       | meaning                                                         |
     * | missing     | the extension in use was built without Swow\Debug\Breakpoints   |
     * | jit         | opcache.jit is on; JIT-compiled code would skip every trap      |
     * | unsupported | the platform, VM kind or CPU is not supported (e.g. Windows)    |
     *
     * @return array{available: bool, reason: string|null, cause: string|null, vmKind?: string, jit?: bool, optimizer?: bool, warning?: string|null}
     */
    public function getStatus(): array
    {
        if (!class_exists(self::ENGINE_CLASS)) {
            return ['available' => false, 'reason' => 'The Swow extension in use has no breakpoint engine (Swow\Debug\Breakpoints)', 'cause' => 'missing'];
        }
        try {
            $status = self::engine('getStatus');
        } catch (Throwable $throwable) {
            return ['available' => false, 'reason' => $throwable->getMessage(), 'cause' => 'unsupported'];
        }
        if (!is_array($status)) {
            return ['available' => false, 'reason' => 'Unexpected engine status', 'cause' => 'unsupported'];
        }
        $status += ['available' => false, 'reason' => null];
        $status['cause'] = $status['available'] ? null : (($status['jit'] ?? false) ? 'jit' : 'unsupported');

        return $status;
    }

    /**
     * Conditions the client should know about although nothing is unavailable,
     * e.g. the opcache optimizer: it drops stores to variables that are never read again
     * and merges statements, so variables and line breakpoints may differ from the source.
     *
     * @return string[]
     */
    public function getWarnings(): array
    {
        $warning = $this->getStatus()['warning'] ?? null;

        return is_string($warning) && $warning !== '' ? [$warning] : [];
    }

    public function isAvailable(): bool
    {
        return (bool) $this->getStatus()['available'];
    }

    public function requireAvailable(): void
    {
        $status = $this->getStatus();
        if (!$status['available']) {
            throw new DebuggerException(
                'Breakpoint engine is unavailable: ' . ($status['reason'] ?? 'unknown reason'),
                DebuggerException::ENGINE_UNAVAILABLE,
                ['cause' => $status['cause'], 'reason' => $status['reason'], 'jit' => $status['jit'] ?? null, 'vmKind' => $status['vmKind'] ?? null]
            );
        }
        if (!$this->handlerInstalled) {
            self::engine('setHitHandler', [$this, 'onHit']);
            $this->handlerInstalled = true;
        }
    }

    /**
     * Keep a coroutine of the debugger from stopping at breakpoints, e.g. a session
     * evaluating code that runs through a breakpointed line would otherwise pause itself.
     */
    public function ignore(Coroutine $coroutine): void
    {
        if (!class_exists(self::ENGINE_CLASS)) {
            return;
        }
        try {
            // works whether or not traps are usable, and costs nothing when they are not
            self::engine('ignore', $coroutine);
        } catch (Throwable) {
        }
    }

    /**
     * The level a breakpoint spec needs: a log point without condition only reads variables.
     *
     * @param array<string, mixed> $spec
     */
    public static function requiredLevel(array $spec): string
    {
        $action = $spec['action'] ?? 'pause';
        if ($action === 'log' && empty($spec['condition'])) {
            return DebuggerLevel::INSPECT;
        }

        return DebuggerLevel::CONTROL;
    }

    /**
     * @param array<string, mixed> $spec protocol spec, see breakpoint.set
     * @return array<string, mixed>
     */
    public function add(?Session $session, array $spec): array
    {
        $this->requireAvailable();
        $engineSpec = $this->toEngineSpec($spec);
        $result = self::engine('add', $engineSpec);
        $id = (int) $result['id'];
        $expireSeconds = $spec['expireSeconds'] ?? null;
        $expiresAt = is_int($expireSeconds) && $expireSeconds > 0 ? microtime(true) + $expireSeconds : null;
        $this->owners[$id] = $session?->id;
        if ($session !== null) {
            $session->breakpoints[$id] = $expiresAt;
        } else {
            $this->agentBreakpoints[$id] = $expiresAt;
        }
        if ($expiresAt !== null) {
            $this->agent->ensureHousekeeping();
        }

        return [
            'breakpointId' => $id,
            'verified' => (bool) ($result['verified'] ?? false),
            'file' => $engineSpec['file'] ?? null,
            'line' => $result['line'] ?? null,
            'message' => $result['message'] ?? null,
            'expiresAt' => $expiresAt,
        ];
    }

    public function remove(?Session $session, int $id): bool
    {
        $this->requireAvailable();
        if (!array_key_exists($id, $this->owners)) {
            return false;
        }
        $owner = $this->owners[$id];
        if ($session !== null && $owner !== null && $owner !== $session->id && !DebuggerLevel::allows($session->getLevel(), DebuggerLevel::CONTROL)) {
            throw new DebuggerException("Breakpoint #{$id} belongs to another session", DebuggerException::CONTROLLED_BY_OTHER_SESSION);
        }
        $this->forget($id);

        return (bool) self::engine('remove', $id);
    }

    public function clear(Session $session): int
    {
        $this->requireAvailable();
        $removed = 0;
        foreach ($session->breakpoints as $id => $_) {
            $this->forget($id);
            if (self::engine('remove', $id)) {
                $removed++;
            }
        }

        return $removed;
    }

    /** @return array<int, array<string, mixed>> */
    public function list(): array
    {
        if (!$this->isAvailable()) {
            return [];
        }
        $items = [];
        foreach (self::engine('list') as $item) {
            $id = (int) $item['id'];
            $item['breakpointId'] = $id;
            $item['sessionId'] = $this->owners[$id] ?? null;
            $items[] = $item;
        }

        return $items;
    }

    /** @return array{paused: bool, pausePending: bool, leaseExpiresAt: float|null} */
    public function pause(Session $session, Coroutine $coroutine, ?int $leaseSeconds): array
    {
        $this->requireAvailable();
        $this->claim($session, $coroutine);
        $limit = $this->agent->getConfig()->pauseLeaseSeconds;
        if ($limit !== null) {
            $leaseSeconds = $leaseSeconds === null ? $limit : min($leaseSeconds, $limit);
        }
        $expiresAt = $leaseSeconds !== null && $leaseSeconds > 0 ? microtime(true) + $leaseSeconds : null;
        self::engine('pause', $coroutine);
        $session->pausedCoroutines[$coroutine->getId()] = $expiresAt;
        if ($expiresAt !== null) {
            $this->agent->ensureHousekeeping();
        }

        return [
            'paused' => (bool) self::engine('isPaused', $coroutine),
            'pausePending' => (bool) self::engine('isPausePending', $coroutine),
            'leaseExpiresAt' => $expiresAt,
        ];
    }

    public function resume(Session $session, Coroutine $coroutine): bool
    {
        $this->requireAvailable();
        $this->claim($session, $coroutine);
        $this->release($coroutine->getId());

        return (bool) self::engine('resume', $coroutine);
    }

    public function step(Session $session, Coroutine $coroutine, string $kind): bool
    {
        $this->requireAvailable();
        $this->claim($session, $coroutine);
        $engine = self::ENGINE_CLASS;
        $mode = match ($kind) {
            'into' => $engine::STEP_INTO,
            'over' => $engine::STEP_OVER,
            'out' => $engine::STEP_OUT,
            default => throw new DebuggerException("Unknown step kind '{$kind}', expected into, over or out", DebuggerException::INVALID_PARAMS),
        };
        if (!self::engine('isPaused', $coroutine)) {
            throw new DebuggerException("Coroutine#{$coroutine->getId()} is not paused", DebuggerException::NOT_PAUSED);
        }

        return (bool) self::engine('step', $coroutine, $mode);
    }

    /** @return array{paused: bool, pausePending: bool, controlledBy: string|null} */
    public function getDebugState(Coroutine $coroutine): array
    {
        if (!$this->isAvailable()) {
            return ['paused' => false, 'pausePending' => false, 'controlledBy' => null];
        }

        return [
            'paused' => (bool) self::engine('isPaused', $coroutine),
            'pausePending' => (bool) self::engine('isPausePending', $coroutine),
            'controlledBy' => $this->controllers[$coroutine->getId()] ?? null,
        ];
    }

    /** Remove the session's breakpoints and resume what it paused */
    public function releaseSession(Session $session): void
    {
        if ($session->breakpoints === [] && $session->pausedCoroutines === []) {
            return;
        }
        if (!$this->isAvailable()) {
            $session->breakpoints = $session->pausedCoroutines = [];

            return;
        }
        foreach ($session->breakpoints as $id => $_) {
            $this->forget($id);
            try {
                self::engine('remove', $id);
            } catch (Throwable) {
            }
        }
        $session->breakpoints = [];
        $this->resumeAll($session, 'session.closed');
    }

    /** Resume everything a session paused, e.g. when its elevation or lease ends */
    public function resumeAll(Session $session, string $why): void
    {
        foreach ($session->pausedCoroutines as $coroutineId => $_) {
            $this->autoResume($session, $coroutineId, $why);
        }
        $session->pausedCoroutines = [];
    }

    public function autoResume(Session $session, int $coroutineId, string $why): void
    {
        unset($session->pausedCoroutines[$coroutineId]);
        $this->release($coroutineId);
        $coroutine = Coroutine::get($coroutineId);
        if ($coroutine === null || !$coroutine->isExecuting()) {
            return;
        }
        try {
            self::engine('resume', $coroutine);
        } catch (Throwable) {
        }
        $this->agent->getAudit()->log('coroutine.autoResume', $session->describe() + ['coroutineId' => $coroutineId, 'why' => $why]);
    }

    /** Called by the housekeeper: drop expired leases and breakpoints */
    public function expire(Session $session, float $now): void
    {
        foreach ($session->pausedCoroutines as $coroutineId => $expiresAt) {
            if ($expiresAt !== null && $expiresAt <= $now) {
                $this->autoResume($session, $coroutineId, 'lease.expired');
            }
        }
        foreach ($session->breakpoints as $id => $expiresAt) {
            if ($expiresAt !== null && $expiresAt <= $now) {
                $this->forget($id);
                try {
                    self::engine('remove', $id);
                } catch (Throwable) {
                }
                $this->agent->publish('breakpoint.expired', ['breakpointId' => $id], $session);
            }
        }
    }

    public function expireAgentBreakpoints(float $now): void
    {
        foreach ($this->agentBreakpoints as $id => $expiresAt) {
            if ($expiresAt !== null && $expiresAt <= $now) {
                $this->forget($id);
                try {
                    self::engine('remove', $id);
                } catch (Throwable) {
                }
            }
        }
    }

    public function hasExpiringItems(): bool
    {
        foreach ($this->agentBreakpoints as $expiresAt) {
            if ($expiresAt !== null) {
                return true;
            }
        }

        return false;
    }

    public function shutdown(): void
    {
        if ($this->handlerInstalled && class_exists(self::ENGINE_CLASS)) {
            try {
                foreach ($this->agentBreakpoints as $id => $_) {
                    self::engine('remove', $id);
                }
                self::engine('setHitHandler', null);
            } catch (Throwable) {
            }
        }
        $this->handlerInstalled = false;
        $this->owners = $this->agentBreakpoints = $this->controllers = [];
    }

    /**
     * Hit callback of the engine. It runs in the coroutine that hit the breakpoint,
     * under the debug flag; the engine pauses the coroutine after this returns (action pause).
     *
     * | reason     | topic            | extra fields                                  |
     * | breakpoint | coroutine.paused | kind                                          |
     * | exception  | coroutine.paused | exception {class, message}                    |
     * | step/pause | coroutine.paused | (no breakpoint id or kind)                    |
     * | log        | logpoint         | message                                       |
     * | error      | breakpoint.error | error (condition or log template failed)      |
     *
     * "kind" is also missing when the breakpoint was removed by maxHits before the hit was reported.
     *
     * @param array<string, mixed> $hit {id, kind?, reason, coroutineId, file, line, function, hitCount, logMessage?, error?, exception?}
     */
    public function onHit(array $hit): void
    {
        $reason = $hit['reason'] ?? 'breakpoint';
        $coroutineId = (int) ($hit['coroutineId'] ?? 0);
        // id 0 means no breakpoint (step, pause)
        $breakpointId = !empty($hit['id']) ? (int) $hit['id'] : null;
        $target = null;
        if ($reason === 'step' || $reason === 'pause') {
            $sessionId = $this->controllers[$coroutineId] ?? null;
        } else {
            $sessionId = $breakpointId !== null ? ($this->owners[$breakpointId] ?? null) : null;
        }
        if ($sessionId !== null) {
            $target = $this->agent->getSession($sessionId);
        }
        $frame = ['file' => $hit['file'] ?? null, 'line' => $hit['line'] ?? null, 'function' => $hit['function'] ?? null];
        $data = ['reason' => $reason, 'breakpointId' => $breakpointId, 'kind' => $hit['kind'] ?? null, 'coroutineId' => $coroutineId, 'frame' => $frame, 'hitCount' => $hit['hitCount'] ?? null];
        if (isset($hit['exception'])) {
            $data['exception'] = $hit['exception'];
        }
        if ($reason === 'log') {
            $topic = 'logpoint';
            $data['message'] = $hit['logMessage'] ?? null;
        } elseif ($reason === 'error') {
            $topic = 'breakpoint.error';
            $data['error'] = $hit['error'] ?? null;
        } else {
            $topic = 'coroutine.paused';
            if ($target !== null && !isset($this->controllers[$coroutineId])) {
                // the owner of the breakpoint now controls the paused coroutine
                $this->controllers[$coroutineId] = $target->id;
                $target->pausedCoroutines[$coroutineId] ??= null;
            }
        }
        $this->agent->publish($topic, $data, $target);
    }

    /**
     * @param array<string, mixed> $spec
     * @return array<string, mixed>
     */
    private function toEngineSpec(array $spec): array
    {
        $kind = $spec['kind'] ?? null;
        if ($kind === null) {
            $kind = isset($spec['function']) ? 'function' : (isset($spec['exception']) || isset($spec['exceptionClass']) ? 'exception' : 'line');
        }
        if (!in_array($kind, ['line', 'function', 'functionExit', 'exception'], true)) {
            throw new DebuggerException("Unknown breakpoint kind '{$kind}'", DebuggerException::INVALID_PARAMS);
        }
        $engineSpec = ['kind' => $kind];
        if ($kind === 'line') {
            if (!is_string($spec['file'] ?? null) || !is_int($spec['line'] ?? null)) {
                throw new DebuggerException('Line breakpoints need "file" and "line"', DebuggerException::INVALID_PARAMS);
            }
            $engineSpec['file'] = self::resolveFile($spec['file']);
            $engineSpec['line'] = $spec['line'];
        } elseif ($kind === 'exception') {
            $engineSpec['exception'] = (string) ($spec['exceptionClass'] ?? $spec['exception'] ?? '');
        } else {
            $engineSpec['function'] = (string) ($spec['function'] ?? '');
        }
        if (isset($spec['condition'])) {
            $engineSpec['condition'] = (string) $spec['condition'];
        }
        $hitCondition = $spec['hitCondition'] ?? null;
        if (is_array($hitCondition)) {
            $hitCondition = ($hitCondition['op'] ?? '>=') . ($hitCondition['value'] ?? 1);
        }
        if ($hitCondition !== null) {
            $engineSpec['hitCondition'] = (string) $hitCondition;
        }
        if (isset($spec['coroutineIds'])) {
            $engineSpec['coroutineIds'] = (array) $spec['coroutineIds'];
        }
        $action = $spec['action'] ?? 'pause';
        $engineSpec['action'] = $action;
        $log = $spec['log'] ?? [];
        if ($action === 'log') {
            $engineSpec['logMessage'] = (string) ($log['template'] ?? $spec['logMessage'] ?? '');
        }
        $maxHits = $log['maxHits'] ?? $spec['maxHits'] ?? null;
        if ($maxHits !== null) {
            $engineSpec['maxHits'] = (int) $maxHits;
        }

        return $engineSpec;
    }

    /**
     * Accept a basename or a path suffix like the old SDB did ("Foo.php"),
     * resolved against the files this process has loaded; ambiguous or unknown names are kept as given.
     */
    private static function resolveFile(string $file): string
    {
        if (str_starts_with($file, '/') || (isset($file[1]) && $file[1] === ':')) {
            return $file;
        }
        $matches = [];
        foreach (get_included_files() as $included) {
            if (str_ends_with($included, '/' . $file) || $included === $file) {
                $matches[] = $included;
            }
        }

        return count($matches) === 1 ? $matches[0] : $file;
    }

    private function claim(Session $session, Coroutine $coroutine): void
    {
        $id = $coroutine->getId();
        $owner = $this->controllers[$id] ?? null;
        if ($owner !== null && $owner !== $session->id && $this->agent->getSession($owner) !== null) {
            throw new DebuggerException("Coroutine#{$id} is controlled by session {$owner}", DebuggerException::CONTROLLED_BY_OTHER_SESSION, ['sessionId' => $owner]);
        }
        $this->controllers[$id] = $session->id;
    }

    private function release(int $coroutineId): void
    {
        unset($this->controllers[$coroutineId]);
    }

    private function forget(int $id): void
    {
        $owner = $this->owners[$id] ?? null;
        unset($this->owners[$id], $this->agentBreakpoints[$id]);
        if ($owner !== null) {
            $session = $this->agent->getSession($owner);
            if ($session !== null) {
                unset($session->breakpoints[$id]);
            }
        }
    }

    private static function engine(string $method, mixed ...$arguments): mixed
    {
        return (self::ENGINE_CLASS . '::' . $method)(...$arguments);
    }
}
