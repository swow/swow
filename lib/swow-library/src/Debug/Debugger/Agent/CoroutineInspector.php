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

use ReflectionFunction;
use ReflectionMethod;
use Swow\Coroutine;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerException;
use Throwable;

use function array_values;
use function function_exists;
use function intdiv;
use function is_array;
use function method_exists;
use function str_starts_with;
use function Swow\Debug\getCoroutineSummaries;
use function Swow\Debug\getResources;

use const DEBUG_BACKTRACE_IGNORE_ARGS;

/**
 * Reads coroutines for the protocol methods.
 *
 * A frame here is one execution level of the coroutine:
 *
 * | index | function          | file:line                                      |
 * | 0     | usleep (internal) | where usleep was called (inside inner())      |
 * | 1     | inner             | the current line inside inner()               |
 * | 2     | outer             | where outer() called inner()                  |
 *
 * so the variables of frame N are getDefinedVars(N) and its position is
 * getExecutedFilename(N):getExecutedLineno(N). Internal frames show the position of their caller
 * and expose the caller's variables.
 */
final class CoroutineInspector
{
    /** @var array<string, bool> */
    private static array $internalCache = [];

    public function __construct(private DebuggerAgent $agent)
    {
    }

    public function get(int $id): Coroutine
    {
        $coroutine = Coroutine::get($id);
        if ($coroutine === null || !$coroutine->isExecuting()) {
            throw new DebuggerException("Coroutine#{$id} not found", DebuggerException::COROUTINE_NOT_FOUND, ['coroutineId' => $id]);
        }

        return $coroutine;
    }

    /** Coroutines that side-effecting methods may act on: not the agent's own, not the caller, not main */
    public function getForControl(int $id): Coroutine
    {
        $coroutine = $this->get($id);
        if ($this->agent->isAgentCoroutine($coroutine) || $coroutine === Coroutine::getCurrent()) {
            throw new DebuggerException("Coroutine#{$id} belongs to the debugger", DebuggerException::INVALID_PARAMS, ['coroutineId' => $id]);
        }

        return $coroutine;
    }

    /**
     * Every coroutine of this thread except the agent's own, without stacks.
     *
     * @return array<int, array<string, mixed>>
     */
    public function summaries(): array
    {
        $agentIds = $this->agent->getAgentCoroutineIds();
        $items = [];
        if (function_exists('Swow\Debug\getCoroutineSummaries')) {
            foreach (getCoroutineSummaries() as $summary) {
                if (isset($agentIds[$summary['id']])) {
                    continue;
                }
                $summary['wait'] = self::normalizeWait($summary['wait'] ?? null);
                $items[] = $summary;
            }

            return $items;
        }
        // extensions without the observability API: the fields Coroutine always had
        foreach (Coroutine::getAll() as $coroutine) {
            if (isset($agentIds[$coroutine->getId()])) {
                continue;
            }
            $items[] = [
                'id' => $coroutine->getId(),
                'role' => $coroutine === Coroutine::getMain() ? 'main' : null,
                'state' => $coroutine->getStateName(),
                'parentId' => null,
                'label' => null,
                'switches' => $coroutine->getSwitches(),
                'startedAt' => null,
                'elapsedMs' => $coroutine->getElapsed(),
                'busyNs' => null,
                'createdBy' => null,
                'wait' => null,
            ];
        }

        return $items;
    }

    /**
     * Resources of this thread without the debugger's own: its listening endpoints,
     * client connections and queues (every waiter/owner of them is an agent coroutine).
     *
     * @return array<int, array<string, mixed>>|null null when the extension can not list resources
     */
    public function resources(): ?array
    {
        if (!function_exists('Swow\Debug\getResources')) {
            return null;
        }
        $agentIds = $this->agent->getAgentCoroutineIds();
        $endpoints = [];
        foreach ($this->agent->describeTransports() as $transport) {
            $endpoints[$transport['address']] = true;
        }
        $items = [];
        foreach (getResources() as $resource) {
            if (($resource['state'] ?? null) === 'listening' && isset($endpoints[$resource['local'] ?? ''])) {
                continue;
            }
            $users = [...($resource['waiters'] ?? []), ...($resource['owners'] ?? [])];
            if ($users !== []) {
                $foreign = false;
                foreach ($users as $id) {
                    if (!isset($agentIds[$id])) {
                        $foreign = true;
                        break;
                    }
                }
                if (!$foreign) {
                    continue;
                }
            }
            $items[] = $resource;
        }

        return $items;
    }

    /** @return array<string, mixed> */
    public function summary(Coroutine $coroutine): array
    {
        $hasObservability = method_exists($coroutine, 'getWait');

        return [
            'id' => $coroutine->getId(),
            'role' => $coroutine === Coroutine::getMain() ? 'main' : null,
            'state' => $coroutine->getStateName(),
            'parentId' => $hasObservability ? $coroutine->getParentId() : null,
            'label' => $hasObservability ? $coroutine->getLabel() : null,
            'switches' => $coroutine->getSwitches(),
            'elapsedMs' => $coroutine->getElapsed(),
            'busyNs' => $hasObservability ? $coroutine->getBusyTime() : null,
            'createdBy' => $hasObservability ? $coroutine->getCreatedLocation() : null,
            'wait' => $hasObservability ? self::normalizeWait($coroutine->getWait()) : null,
        ];
    }

    /**
     * Keep the wait small and in milliseconds; the resource itself is listed by resource.list.
     *
     * @param array<string, mixed>|null $wait
     * @return array<string, mixed>|null
     */
    public static function normalizeWait(?array $wait): ?array
    {
        if ($wait === null) {
            return null;
        }
        $normalized = [
            'kind' => $wait['kind'] ?? 'none',
            'op' => $wait['op'] ?? null,
            'durationMs' => isset($wait['durationNs']) ? intdiv((int) $wait['durationNs'], 1000000) : null,
            'timeoutMs' => isset($wait['timeoutNs']) ? intdiv((int) $wait['timeoutNs'], 1000000) : null,
            'resourceId' => $wait['resourceId'] ?? null,
        ];
        $object = $wait['object'] ?? null;
        if (is_array($object)) {
            foreach (['label', 'peer', 'local', 'pid', 'signal', 'host', 'path', 'channels'] as $key) {
                if (isset($object[$key])) {
                    $normalized[$key] = $object[$key];
                }
            }
        }

        return $normalized;
    }

    /**
     * @param callable(mixed): array<string, mixed>|null $renderArgument renders argument values when given
     * @return array<int, array<string, mixed>>
     */
    public function frames(Coroutine $coroutine, int $limit = 50, ?callable $renderArgument = null): array
    {
        try {
            $trace = $coroutine->getTrace(0, $limit, $renderArgument === null ? DEBUG_BACKTRACE_IGNORE_ARGS : 0);
        } catch (Throwable) {
            return [];
        }
        $frames = [];
        foreach (array_values($trace) as $level => $traceFrame) {
            /** @var array<string, mixed> $traceFrame the stub types the frame too narrowly (no type, nullable file/line) */
            $function = ($traceFrame['class'] ?? '') . ($traceFrame['type'] ?? '') . ($traceFrame['function'] ?? '');
            try {
                $file = $coroutine->getExecutedFilename($level);
                $line = $coroutine->getExecutedLineno($level);
            } catch (Throwable) {
                $file = $traceFrame['file'] ?? null;
                $line = $traceFrame['line'] ?? null;
            }
            $frame = [
                'index' => $level,
                'function' => $function === '' ? null : $function,
                'file' => $file === '' ? null : $file,
                'line' => $line ?: null,
                'internal' => self::isInternal($traceFrame),
            ];
            if ($renderArgument !== null) {
                $arguments = [];
                foreach ($traceFrame['args'] ?? [] as $argument) {
                    $arguments[] = $renderArgument($argument);
                }
                $frame['args'] = $arguments;
            }
            $frames[] = $frame;
        }

        return $frames;
    }

    /**
     * The innermost frame that is user code and not Swow's own library, i.e. the business code waiting.
     *
     * @param array<int, array<string, mixed>> $frames
     * @return array<string, mixed>|null
     */
    public static function firstUserFrame(array $frames): ?array
    {
        foreach ($frames as $frame) {
            if ($frame['internal'] || $frame['function'] === null) {
                continue;
            }
            if (str_starts_with($frame['function'], 'Swow\\')) {
                continue;
            }

            return $frame;
        }

        return null;
    }

    /** @param array<string, mixed> $traceFrame */
    public static function isInternal(array $traceFrame): bool
    {
        $function = $traceFrame['function'] ?? '';
        $class = $traceFrame['class'] ?? null;
        if ($function === '' || str_starts_with($function, '{')) {
            // {main}, {closure...}
            return false;
        }
        $key = ($class ?? '') . '::' . $function;
        if (isset(self::$internalCache[$key])) {
            return self::$internalCache[$key];
        }
        try {
            if ($class !== null) {
                $internal = method_exists($class, $function) && (new ReflectionMethod($class, $function))->isInternal();
            } else {
                $internal = function_exists($function) && (new ReflectionFunction($function))->isInternal();
            }
        } catch (Throwable) {
            $internal = false;
        }

        return self::$internalCache[$key] = $internal;
    }
}
