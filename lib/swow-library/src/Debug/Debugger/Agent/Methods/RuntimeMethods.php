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

namespace Swow\Debug\Debugger\Agent\Methods;

use SplFileObject;
use Swow\Coroutine;
use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\DebuggerException;
use Swow\Debug\Debugger\DebuggerLevel;
use Swow\Extension;
use Swow\Library;
use Swow\Watchdog;
use Throwable;
use WeakMap;

use function array_reverse;
use function array_slice;
use function class_exists;
use function count;
use function function_exists;
use function get_included_files;
use function implode;
use function in_array;
use function ini_get;
use function ini_get_all;
use function intdiv;
use function memory_get_peak_usage;
use function memory_get_usage;
use function method_exists;
use function microtime;
use function rtrim;
use function str_contains;
use function str_replace;
use function Swow\Debug\getEventLoopDelay;
use function Swow\Debug\getEventLoopMetrics;
use function Swow\Debug\getProfile;
use function Swow\Debug\getThreadStatuses;
use function Swow\Debug\startProfiler;
use function Swow\Debug\stopProfiler;
use function usleep;
use function usort;

use const PHP_VERSION;
use const PHP_ZTS;

/**
 * Observe-level methods: nothing here runs user code or returns business values.
 *
 * runtime.info, coroutine.list, coroutine.get, coroutine.zombies, source.get,
 * resource.list, watchdog.events, profile.sample, breakpoint.list
 */
final class RuntimeMethods extends AbstractMethods
{
    public const MAX_PROFILE_MS = 30000;

    public function register(MethodRegistry $registry): void
    {
        $registry
            ->register('runtime.info', DebuggerLevel::OBSERVE, [$this, 'runtimeInfo'])
            ->register('coroutine.list', DebuggerLevel::OBSERVE, [$this, 'coroutineList'])
            ->register('coroutine.get', DebuggerLevel::OBSERVE, [$this, 'coroutineGet'])
            ->register('coroutine.zombies', DebuggerLevel::OBSERVE, [$this, 'coroutineZombies'])
            ->register('source.get', DebuggerLevel::OBSERVE, [$this, 'sourceGet'])
            ->register('resource.list', DebuggerLevel::OBSERVE, [$this, 'resourceList'])
            ->register('watchdog.events', DebuggerLevel::OBSERVE, [$this, 'watchdogEvents'])
            ->register('profile.sample', DebuggerLevel::OBSERVE, [$this, 'profileSample'])
            ->register('breakpoint.list', DebuggerLevel::OBSERVE, [$this, 'breakpointList']);
    }

    /** @return array<string, mixed> */
    public static function collectRuntime(): array
    {
        $byState = [];
        $total = 0;
        foreach (Coroutine::getAll() as $coroutine) {
            $state = $coroutine->getStateName();
            $byState[$state] = ($byState[$state] ?? 0) + 1;
            $total++;
        }
        $ini = [];
        foreach (ini_get_all('swow', false) ?: [] as $name => $value) {
            $ini[$name] = $value;
        }
        foreach (['opcache.enable_cli', 'opcache.jit', 'memory_limit'] as $name) {
            $value = ini_get($name);
            if ($value !== false) {
                $ini[$name] = $value;
            }
        }

        return [
            'php' => PHP_VERSION,
            'swowExtension' => class_exists(Extension::class) ? Extension::VERSION : null,
            'swowLibrary' => Library::VERSION,
            'zts' => (bool) PHP_ZTS,
            'memory' => ['usage' => memory_get_usage(), 'peak' => memory_get_peak_usage(), 'realUsage' => memory_get_usage(true)],
            'coroutines' => ['total' => $total, 'byState' => $byState],
            'globalSwitches' => Coroutine::getGlobalSwitches(),
            'eventLoop' => self::collectEventLoop(),
            'watchdog' => ['running' => Watchdog::isRunning()],
            'threads' => function_exists('Swow\Debug\getThreadStatuses') ? getThreadStatuses() : null,
            'ini' => $ini,
        ];
    }

    /** @return array<string, mixed>|null */
    public static function collectEventLoop(): ?array
    {
        if (!function_exists('Swow\Debug\getEventLoopMetrics')) {
            return null;
        }
        $loop = getEventLoopMetrics();
        try {
            $loop['delay'] = getEventLoopDelay();
        } catch (Throwable) {
            // the delay monitor is opt-in (Swow\Debug\startEventLoopDelayMonitor())
            $loop['delay'] = null;
        }

        return $loop;
    }

    /**
     * @param array<string, mixed> $params
     * @return array<string, mixed>
     */
    public function runtimeInfo(Session $session, array $params): array
    {
        return ['unit' => $this->agent->getUnit()] + self::collectRuntime();
    }

    /**
     * @param array<string, mixed> $params state, minElapsedMs, waitKind, label, limit, cursor, include[topFrame|frames]
     * @return array<string, mixed>
     */
    public function coroutineList(Session $session, array $params): array
    {
        $state = self::optionalString($params, 'state');
        $waitKind = self::optionalString($params, 'waitKind');
        $label = self::optionalString($params, 'label');
        $minElapsedMs = self::int($params, 'minElapsedMs', 0, 0);
        $limit = self::int($params, 'limit', 100, 1, 1000);
        $cursor = self::int($params, 'cursor', 0, 0);
        $include = self::array($params, 'include');
        $inspector = $this->agent->getInspector();
        $items = [];
        foreach ($inspector->summaries() as $summary) {
            if ($state !== null && $summary['state'] !== $state) {
                continue;
            }
            if ($summary['elapsedMs'] < $minElapsedMs) {
                continue;
            }
            if ($waitKind !== null && ($summary['wait']['kind'] ?? null) !== $waitKind) {
                continue;
            }
            if ($label !== null && $summary['label'] !== $label) {
                continue;
            }
            $items[] = $summary;
        }
        $total = count($items);
        $page = array_slice($items, $cursor, $limit);
        if (in_array('topFrame', $include, true)) {
            foreach ($page as &$item) {
                $coroutine = Coroutine::get($item['id']);
                $item['topFrame'] = $coroutine === null ? null : ($inspector->frames($coroutine, 1)[0] ?? null);
            }
            unset($item);
        }
        $next = $cursor + $limit;

        return ['items' => $page, 'total' => $total, 'nextCursor' => $next < $total ? $next : null];
    }

    /**
     * @param array<string, mixed> $params id, frames.limit
     * @return array<string, mixed>
     */
    public function coroutineGet(Session $session, array $params): array
    {
        $inspector = $this->agent->getInspector();
        $coroutine = $inspector->get(self::int($params, 'id'));
        $frames = self::array($params, 'frames');
        $limit = self::int($frames, 'limit', 50, 1, 1000);

        return $inspector->summary($coroutine) + [
            'frames' => $inspector->frames($coroutine, $limit),
            'debug' => $this->agent->getBreakpoints()->getDebugState($coroutine),
            'agentOwned' => $this->agent->isAgentCoroutine($coroutine),
        ];
    }

    /**
     * Coroutines whose switch count did not change during the window (the old `zombie` command).
     *
     * @param array<string, mixed> $params windowMs
     * @return array<string, mixed>
     */
    public function coroutineZombies(Session $session, array $params): array
    {
        $windowMs = self::int($params, 'windowMs', 5000, 1, 60000);
        /** @var WeakMap<Coroutine, int> $switches */
        $switches = new WeakMap();
        foreach (Coroutine::getAll() as $coroutine) {
            if (!$this->agent->isAgentCoroutine($coroutine) && $coroutine !== Coroutine::getCurrent()) {
                $switches[$coroutine] = $coroutine->getSwitches();
            }
        }
        usleep($windowMs * 1000);
        $inspector = $this->agent->getInspector();
        $items = [];
        foreach ($switches as $coroutine => $count) {
            if ($coroutine->isExecuting() && $coroutine->getSwitches() === $count) {
                $item = $inspector->summary($coroutine);
                $item['topFrame'] = $inspector->frames($coroutine, 1)[0] ?? null;
                $items[] = $item;
            }
        }

        return ['windowMs' => $windowMs, 'items' => $items];
    }

    /**
     * Lines of a PHP file this process has loaded (other files are refused, so this is not a file reader).
     *
     * @param array<string, mixed> $params file, line, before, after
     * @return array<string, mixed>
     */
    public function sourceGet(Session $session, array $params): array
    {
        $file = self::string($params, 'file');
        if (!in_array($file, get_included_files(), true)) {
            throw new DebuggerException("File {$file} is not a loaded PHP file", DebuggerException::INVALID_PARAMS);
        }
        $line = self::int($params, 'line', 1, 1);
        $before = self::int($params, 'before', 4, 0, 200);
        $after = self::int($params, 'after', 4, 0, 1000);
        $first = $line - $before < 1 ? 1 : $line - $before;
        $source = new SplFileObject($file);
        $source->seek($first - 1);
        $lines = [];
        for ($number = $first; $number <= $line + $after && !$source->eof(); $number++) {
            $content = $source->current();
            $lines[] = ['line' => $number, 'content' => rtrim((string) $content, "\r\n")];
            $source->next();
        }

        return ['file' => $file, 'line' => $line, 'lines' => $lines];
    }

    /**
     * @param array<string, mixed> $params kind, label, limit
     * @return array<string, mixed>
     */
    public function resourceList(Session $session, array $params): array
    {
        $resources = $this->agent->getInspector()->resources();
        if ($resources === null) {
            throw new DebuggerException('The Swow extension in use does not list resources', DebuggerException::ENGINE_UNAVAILABLE);
        }
        $kind = self::optionalString($params, 'kind');
        $label = self::optionalString($params, 'label');
        $limit = self::int($params, 'limit', 500, 1, 10000);
        $items = [];
        $total = 0;
        foreach ($resources as $resource) {
            if ($kind !== null && $resource['kind'] !== $kind) {
                continue;
            }
            if ($label !== null && ($resource['label'] ?? null) !== $label) {
                continue;
            }
            $total++;
            if (count($items) < $limit) {
                $items[] = $resource;
            }
        }

        return ['items' => $items, 'total' => $total, 'truncated' => $total > count($items)];
    }

    /**
     * @param array<string, mixed> $params sinceSeq, limit
     * @return array<string, mixed>
     */
    public function watchdogEvents(Session $session, array $params): array
    {
        $sinceSeq = self::int($params, 'sinceSeq', 0, 0);
        $limit = self::int($params, 'limit', 32, 1, 1000);
        $events = [];
        if (method_exists(Watchdog::class, 'getRecentEvents')) {
            foreach (Watchdog::getRecentEvents() as $event) {
                if ((int) ($event['seq'] ?? 0) > $sinceSeq) {
                    $events[] = $event;
                }
            }
        }

        return [
            'running' => Watchdog::isRunning(),
            'events' => array_slice($events, -$limit),
            'threads' => function_exists('Swow\Debug\getThreadStatuses') ? getThreadStatuses() : null,
        ];
    }

    /**
     * Sample the stacks of this thread for a while. Samples are taken in C; only the result is read here.
     *
     * @param array<string, mixed> $params durationMs, intervalMs, maxDepth
     * @return array<string, mixed>
     */
    public function profileSample(Session $session, array $params): array
    {
        if (!function_exists('Swow\Debug\startProfiler')) {
            throw new DebuggerException('The Swow extension in use has no profiler', DebuggerException::ENGINE_UNAVAILABLE);
        }
        $durationMs = self::int($params, 'durationMs', 5000, 1, self::MAX_PROFILE_MS);
        $intervalMs = self::int($params, 'intervalMs', 10, 1, 1000);
        $maxDepth = self::int($params, 'maxDepth', 64, 1, 512);
        if (getProfile()['running']) {
            throw new DebuggerException('A profile is already being sampled', DebuggerException::BUSY);
        }
        $startedAt = microtime(true);
        startProfiler($intervalMs, $maxDepth);
        try {
            usleep($durationMs * 1000);
        } finally {
            stopProfiler();
        }
        $profile = getProfile(true);
        $folded = [];
        foreach ($profile['stacks'] as $stack) {
            $names = [];
            foreach (array_reverse($stack['frames']) as $frame) {
                $name = ($frame['class'] ?? '') !== '' ? "{$frame['class']}::{$frame['function']}" : ($frame['function'] ?? '?');
                $names[] = str_contains($name, ';') ? str_replace(';', ',', $name) : $name;
            }
            $folded[] = implode(';', $names) . ' ' . $stack['count'];
        }

        return [
            'startedAt' => $startedAt,
            'durationMs' => intdiv((int) $profile['durationNs'], 1000000),
            'intervalMs' => intdiv((int) $profile['intervalNs'], 1000000),
            'samples' => $profile['samples'],
            'idleSamples' => $profile['idleSamples'],
            'stacks' => $profile['stacks'],
            'folded' => $folded,
        ];
    }

    /**
     * @param array<string, mixed> $params
     * @return array<string, mixed>
     */
    public function breakpointList(Session $session, array $params): array
    {
        $bridge = $this->agent->getBreakpoints();
        $status = $bridge->getStatus();
        $items = $bridge->list();
        usort($items, static fn(array $a, array $b): int => $a['breakpointId'] <=> $b['breakpointId']);

        return ['engine' => $status, 'items' => $items];
    }
}
