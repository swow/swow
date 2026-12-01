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
use Swow\Debug\Debugger\Agent\Methods\RuntimeMethods;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Watchdog;
use Throwable;

use function array_slice;
use function count;
use function function_exists;
use function getenv;
use function hrtime;
use function intdiv;
use function is_string;
use function max;
use function method_exists;
use function microtime;
use function sort;
use function strrpos;
use function substr;
use function usort;

/**
 * Builds `swow.sdb.snapshot/1`: everything needed to draw a live architecture diagram in one call.
 *
 * The whole document is built without switching coroutines, so it is one consistent moment.
 * Cost control, because the event loop is held while building:
 *
 * | part                                   | cost                         | bounded by          |
 * | counts, groups, hotspots, wait edges   | one pass, no stacks          | always complete     |
 * | detailed coroutines with top frames    | reads stacks                 | limits.coroutines, budgetMs |
 * | resources                              | one pass                     | limits.resources    |
 *
 * captureCostMs reports the time actually spent, truncated tells whether the budget cut details.
 * The graph section is pre-aggregated (process -> coroutine groups -> listeners/downstreams)
 * so an AI can draw it directly; findings are rule-based first impressions with their evidence.
 */
final class SnapshotBuilder
{
    public const SCHEMA = 'swow.sdb.snapshot/1';

    /** Well-known ports, only used when a connection has no label; always reported as a guess */
    public const PORT_GUESSES = [
        3306 => 'mysql', 5432 => 'postgresql', 6379 => 'redis', 27017 => 'mongodb', 9200 => 'elasticsearch',
        5672 => 'amqp', 9092 => 'kafka', 11211 => 'memcached', 2379 => 'etcd', 8848 => 'nacos',
        80 => 'http', 443 => 'https', 8080 => 'http', 9000 => 'php-fpm/http', 1433 => 'mssql', 1521 => 'oracle',
    ];

    public const DEFAULT_LIMITS = ['coroutines' => 200, 'frames' => 8, 'resources' => 500, 'groups' => 100, 'edges' => 1000, 'budgetMs' => 50];

    /** @var array{coroutines: int, frames: int, resources: int, groups: int, edges: int, budgetMs: int} */
    private array $limits;

    private int $startedNs;

    private bool $truncated = false;

    /** @param array<string, int> $limits */
    public function __construct(private DebuggerAgent $agent, array $limits = [])
    {
        $merged = self::DEFAULT_LIMITS;
        foreach ($limits as $name => $value) {
            if (isset($merged[$name])) {
                $merged[$name] = max(0, (int) $value);
            }
        }
        $this->limits = $merged;
    }

    /** @return array<string, mixed> */
    public function build(): array
    {
        $this->startedNs = hrtime(true);
        $unit = $this->agent->getUnit();
        $unitKey = "{$unit['pid']}:{$unit['threadId']}";
        $inspector = $this->agent->getInspector();
        $summaries = $inspector->summaries();
        $resources = $inspector->resources();
        $summaryById = [];
        foreach ($summaries as $summary) {
            $summaryById[$summary['id']] = $summary;
        }

        $groups = $this->buildGroups($summaries);
        $hotspots = $this->buildHotspots($summaries);
        [$waitEdges, $edgesTruncated] = $this->buildWaitEdges($summaries);
        $detailed = $this->buildDetailedCoroutines($summaries, $inspector);
        $this->attachSites($hotspots, $detailed);
        $watchdog = $this->buildWatchdog();
        $runtime = RuntimeMethods::collectRuntime();
        $unitDocument = [
            'unit' => $unit,
            'responsive' => true,
            // e.g. the opcache optimizer: variables that are never read again may be missing
            'warnings' => $this->agent->getBreakpoints()->getWarnings(),
            'captureCostMs' => 0.0,
            'truncated' => false,
            'coverage' => [
                'waitReasons' => function_exists('Swow\Debug\getCoroutineSummaries'),
                'resources' => $resources !== null,
                'watchdog' => method_exists(Watchdog::class, 'getRecentEvents'),
                'eventLoopDelay' => ($runtime['eventLoop']['delay'] ?? null) !== null,
            ],
            'runtime' => $runtime,
            'coroutines' => $detailed,
            'coroutineGroups' => $groups,
            'resources' => $resources === null ? null : $this->trimResources($resources),
            'waitEdges' => $waitEdges,
            'hotspots' => $hotspots,
            'watchdog' => $watchdog,
            'extensions' => $this->buildExtensions(),
        ];
        $graph = $this->buildGraph($unitKey, $unit, $summaries, $summaryById, $resources ?? [], $runtime);
        $graph['findings'] = $this->buildFindings($unitKey, $hotspots, $resources ?? [], $watchdog, $runtime, $groups);
        $unitDocument['truncated'] = $this->truncated || $edgesTruncated;
        $unitDocument['captureCostMs'] = (hrtime(true) - $this->startedNs) / 1e6;

        return [
            'schema' => self::SCHEMA,
            'capturedAt' => microtime(true),
            'host' => [
                'hostname' => $unit['hostname'],
                'podName' => self::env('POD_NAME') ?? self::env('HOSTNAME'),
                'namespace' => self::env('POD_NAMESPACE'),
            ],
            'units' => [$unitDocument],
            'graph' => $graph,
        ];
    }

    private function overBudget(): bool
    {
        return (hrtime(true) - $this->startedNs) / 1e6 > $this->limits['budgetMs'];
    }

    /**
     * Group every coroutine by (where it was created, what it waits for, its label), without reading stacks.
     *
     * @param array<int, array<string, mixed>> $summaries
     * @return array<int, array<string, mixed>>
     */
    private function buildGroups(array $summaries): array
    {
        /** @var array<string, array<string, mixed>> $groups */
        $groups = [];
        foreach ($summaries as $summary) {
            $entry = self::entryOf($summary);
            $wait = self::waitKey($summary['wait'] ?? null);
            $key = "{$entry}|{$wait}|" . ($summary['label'] ?? '');
            if (!isset($groups[$key])) {
                $groups[$key] = ['key' => $key, 'entry' => $entry, 'wait' => $wait, 'label' => $summary['label'] ?? null, 'count' => 0, 'elapsed' => [], 'sampleIds' => []];
            }
            $group = &$groups[$key];
            $group['count']++;
            $group['elapsed'][] = (int) $summary['elapsedMs'];
            if (count($group['sampleIds']) < 3) {
                $group['sampleIds'][] = $summary['id'];
            }
            unset($group);
        }
        foreach ($groups as &$group) {
            sort($group['elapsed']);
            $count = count($group['elapsed']);
            $group['maxElapsedMs'] = $group['elapsed'][$count - 1];
            $group['p50ElapsedMs'] = $group['elapsed'][intdiv($count - 1, 2)];
            unset($group['elapsed']);
        }
        unset($group);
        usort($groups, static fn(array $a, array $b): int => $b['count'] <=> $a['count']);
        if (count($groups) > $this->limits['groups']) {
            $this->truncated = true;
        }

        return array_slice($groups, 0, $this->limits['groups']);
    }

    /**
     * Waiting coroutines grouped by (wait kind/op, resource or peer), ranked by count x average wait.
     *
     * @param array<int, array<string, mixed>> $summaries
     * @return array<int, array<string, mixed>>
     */
    private function buildHotspots(array $summaries): array
    {
        /** @var array<string, array<string, mixed>> $hotspots */
        $hotspots = [];
        foreach ($summaries as $summary) {
            $wait = $summary['wait'] ?? null;
            if ($wait === null || ($wait['kind'] ?? 'none') === 'none') {
                continue;
            }
            $target = $wait['label'] ?? $wait['peer'] ?? $wait['resourceId'] ?? null;
            $key = self::waitKey($wait) . '|' . ($target ?? '');
            if (!isset($hotspots[$key])) {
                $hotspots[$key] = ['wait' => ['kind' => $wait['kind'], 'op' => $wait['op'] ?? null], 'target' => $target, 'coroutines' => 0, 'totalWaitMs' => 0, 'maxWaitMs' => 0, 'sampleIds' => []];
            }
            $durationMs = (int) ($wait['durationMs'] ?? 0);
            $hotspot = &$hotspots[$key];
            $hotspot['coroutines']++;
            $hotspot['totalWaitMs'] += $durationMs;
            $hotspot['maxWaitMs'] = max($hotspot['maxWaitMs'], $durationMs);
            if (count($hotspot['sampleIds']) < 3) {
                $hotspot['sampleIds'][] = $summary['id'];
            }
            unset($hotspot);
        }
        foreach ($hotspots as &$hotspot) {
            $hotspot['avgWaitMs'] = intdiv($hotspot['totalWaitMs'], $hotspot['coroutines']);
            $hotspot['score'] = $hotspot['coroutines'] * $hotspot['avgWaitMs'];
            unset($hotspot['totalWaitMs']);
        }
        unset($hotspot);
        usort($hotspots, static fn(array $a, array $b): int => $b['score'] <=> $a['score']);

        return array_slice($hotspots, 0, 20);
    }

    /**
     * @param array<int, array<string, mixed>> $summaries
     * @return array{0: array<int, array<string, mixed>>, 1: bool}
     */
    private function buildWaitEdges(array $summaries): array
    {
        $edges = [];
        $truncated = false;
        foreach ($summaries as $summary) {
            $wait = $summary['wait'] ?? null;
            if ($wait === null || ($wait['resourceId'] ?? null) === null) {
                continue;
            }
            if (count($edges) >= $this->limits['edges']) {
                $truncated = true;
                break;
            }
            $edges[] = ['from' => "co:{$summary['id']}", 'to' => "res:{$wait['resourceId']}", 'kind' => $wait['kind'], 'op' => $wait['op'] ?? null, 'sinceMs' => $wait['durationMs'] ?? null];
        }

        return [$edges, $truncated];
    }

    /**
     * The longest waiting (then oldest) coroutines with their top frames, until the limit or the budget.
     *
     * @param array<int, array<string, mixed>> $summaries
     * @return array<int, array<string, mixed>>
     */
    private function buildDetailedCoroutines(array $summaries, CoroutineInspector $inspector): array
    {
        usort($summaries, static function (array $a, array $b): int {
            $waitA = (int) ($a['wait']['durationMs'] ?? -1);
            $waitB = (int) ($b['wait']['durationMs'] ?? -1);

            return $waitB <=> $waitA ?: $b['elapsedMs'] <=> $a['elapsedMs'];
        });
        $detailed = [];
        foreach ($summaries as $summary) {
            if (count($detailed) >= $this->limits['coroutines']) {
                $this->truncated = true;
                break;
            }
            if ($this->overBudget()) {
                $this->truncated = true;
                break;
            }
            $coroutine = Coroutine::get($summary['id']);
            $frames = $coroutine === null || $coroutine === Coroutine::getCurrent() ? [] : $inspector->frames($coroutine, $this->limits['frames']);
            $summary['top'] = $frames;
            $summary['site'] = CoroutineInspector::firstUserFrame($frames);
            $detailed[] = $summary;
        }

        return $detailed;
    }

    /**
     * Name each hotspot after the business frame most of its sampled coroutines wait in.
     *
     * @param array<int, array<string, mixed>> $hotspots
     * @param array<int, array<string, mixed>> $detailed
     */
    private function attachSites(array &$hotspots, array $detailed): void
    {
        $siteById = [];
        foreach ($detailed as $item) {
            if ($item['site'] !== null) {
                $siteById[$item['id']] = $item['site']['function'] . ' (' . self::shortPath($item['site']['file']) . ':' . $item['site']['line'] . ')';
            }
        }
        foreach ($hotspots as &$hotspot) {
            $votes = [];
            foreach ($hotspot['sampleIds'] as $id) {
                if (isset($siteById[$id])) {
                    $votes[$siteById[$id]] = ($votes[$siteById[$id]] ?? 0) + 1;
                }
            }
            $site = null;
            $best = 0;
            foreach ($votes as $candidate => $count) {
                if ($count > $best) {
                    $site = $candidate;
                    $best = $count;
                }
            }
            $hotspot['site'] = $site;
        }
        unset($hotspot);
    }

    /** @return array<string, mixed> */
    private function buildWatchdog(): array
    {
        $recent = [];
        if (method_exists(Watchdog::class, 'getRecentEvents')) {
            foreach (array_slice(Watchdog::getRecentEvents(), -10) as $event) {
                if (isset($event['trace'])) {
                    $event['trace'] = array_slice($event['trace'], 0, $this->limits['frames']);
                }
                $recent[] = $event;
            }
        }

        return ['running' => Watchdog::isRunning(), 'recent' => $recent];
    }

    /** @return array<string, mixed> */
    private function buildExtensions(): array
    {
        $extensions = [];
        foreach (DebuggerAgent::getSnapshotExtensions() as $name => $provider) {
            try {
                $extensions[$name] = $provider();
            } catch (Throwable $throwable) {
                $extensions[$name] = ['error' => $throwable->getMessage()];
            }
        }

        return $extensions;
    }

    /**
     * @param array<int, array<string, mixed>> $resources
     * @return array<int, array<string, mixed>>
     */
    private function trimResources(array $resources): array
    {
        if (count($resources) > $this->limits['resources']) {
            $this->truncated = true;
        }

        return array_slice($resources, 0, $this->limits['resources']);
    }

    /**
     * @param array<int, array<string, mixed>> $summaries
     * @param array<int, array<string, mixed>> $summaryById
     * @param array<int, array<string, mixed>> $resources
     * @param array<string, mixed> $unit
     * @param array<string, mixed> $runtime
     * @return array<string, mixed>
     */
    private function buildGraph(string $unitKey, array $unit, array $summaries, array $summaryById, array $resources, array $runtime): array
    {
        $unitId = "unit:{$unitKey}";
        $nodes = [];
        $edges = [];
        $nodes[$unitId] = [
            'id' => $unitId,
            'type' => 'process',
            'label' => ($unit['role'] ?? null) !== null ? "pid {$unit['pid']} ({$unit['role']})" : "pid {$unit['pid']}",
            'metrics' => ['coroutines' => $runtime['coroutines']['total'], 'memory' => $runtime['memory']['usage']],
        ];
        // coroutine groups by entry point (where they were created)
        $groupOf = [];
        foreach ($summaries as $summary) {
            $entry = self::entryOf($summary);
            $groupId = "group:{$unitKey}:{$entry}";
            $groupOf[$summary['id']] = $groupId;
            if (!isset($nodes[$groupId])) {
                $nodes[$groupId] = ['id' => $groupId, 'type' => 'coroutineGroup', 'parent' => $unitId, 'label' => $entry, 'metrics' => ['count' => 0, 'waiting' => 0, 'maxWaitMs' => 0]];
            }
            $nodes[$groupId]['metrics']['count']++;
            if (($summary['wait'] ?? null) !== null) {
                $nodes[$groupId]['metrics']['waiting']++;
                $nodes[$groupId]['metrics']['maxWaitMs'] = max($nodes[$groupId]['metrics']['maxWaitMs'], (int) ($summary['wait']['durationMs'] ?? 0));
            }
        }
        // listeners: accepted connections share the local address of their listener
        $listening = [];
        foreach ($resources as $resource) {
            if (($resource['kind'] ?? null) === 'socket' && ($resource['state'] ?? null) === 'listening' && ($resource['local'] ?? null) !== null) {
                $listenerId = "listen:{$unitKey}:{$resource['local']}";
                $listening[$resource['local']] = $listenerId;
                $nodes[$listenerId] = ['id' => $listenerId, 'type' => 'listener', 'parent' => $unitId, 'label' => ($resource['label'] ?? null) ?? "listening {$resource['local']}", 'metrics' => ['inboundConnections' => 0]];
            }
        }
        $edgeIndex = [];
        $addEdge = static function (string $from, string $to, string $type, int $waiting, int $maxWaitMs) use (&$edges, &$edgeIndex): void {
            $key = "{$from}>{$to}>{$type}";
            if (!isset($edgeIndex[$key])) {
                $edgeIndex[$key] = count($edges);
                $edges[] = ['from' => $from, 'to' => $to, 'type' => $type, 'metrics' => ['connections' => 0, 'waiting' => 0, 'maxWaitMs' => 0]];
            }
            $edge = &$edges[$edgeIndex[$key]];
            $edge['metrics']['connections']++;
            $edge['metrics']['waiting'] += $waiting;
            $edge['metrics']['maxWaitMs'] = max($edge['metrics']['maxWaitMs'], $maxWaitMs);
        };
        foreach ($resources as $resource) {
            $waiters = $resource['waiters'] ?? [];
            $maxWaitMs = 0;
            foreach ($waiters as $waiterId) {
                $maxWaitMs = max($maxWaitMs, (int) ($summaryById[$waiterId]['wait']['durationMs'] ?? 0));
            }
            $owner = $resource['owners'][0] ?? ($waiters[0] ?? null);
            $from = $owner !== null && isset($groupOf[$owner]) ? $groupOf[$owner] : $unitId;
            if (($resource['kind'] ?? null) === 'socket') {
                $state = $resource['state'] ?? null;
                $local = $resource['local'] ?? null;
                $peer = $resource['peer'] ?? null;
                if ($state === 'listening') {
                    continue;
                }
                if ($local !== null && isset($listening[$local])) {
                    // inbound: a client connected to one of our listeners
                    $nodes[$listening[$local]]['metrics']['inboundConnections']++;
                    $addEdge($listening[$local], $from, 'serves', count($waiters), $maxWaitMs);
                    continue;
                }
                if ($peer === null) {
                    continue;
                }
                $label = $resource['label'] ?? null;
                $guess = $label === null ? self::guessService($peer) : null;
                $peerId = 'peer:' . ($label ?? $peer);
                if (!isset($nodes[$peerId])) {
                    $nodes[$peerId] = [
                        'id' => $peerId,
                        'type' => 'downstream',
                        'label' => $label !== null ? "{$label} {$peer}" : ($guess !== null ? "{$peer} ({$guess}?)" : $peer),
                        'address' => $peer,
                        'confidence' => $label !== null ? 'label' : ($guess !== null ? 'port-guess' : 'address'),
                        'guess' => $guess,
                    ];
                }
                $addEdge($from, $peerId, 'connection', count($waiters), $maxWaitMs);
            } elseif (($resource['kind'] ?? null) === 'channel' && $waiters !== []) {
                $channelId = "res:{$unitKey}:{$resource['id']}";
                $nodes[$channelId] ??= ['id' => $channelId, 'type' => 'channel', 'parent' => $unitId, 'label' => ($resource['label'] ?? null) ?? $resource['id'], 'metrics' => ['capacity' => $resource['capacity'] ?? null, 'length' => $resource['length'] ?? null]];
                foreach ($waiters as $waiterId) {
                    $addEdge($groupOf[$waiterId] ?? $unitId, $channelId, 'waitsFor', 1, (int) ($summaryById[$waiterId]['wait']['durationMs'] ?? 0));
                }
            }
        }
        foreach ($edges as &$edge) {
            $edge['severity'] = self::severityOfWait($edge['metrics']['maxWaitMs']);
        }
        unset($edge);

        return ['nodes' => array_values($nodes), 'edges' => $edges];
    }

    /**
     * @param array<int, array<string, mixed>> $hotspots
     * @param array<int, array<string, mixed>> $resources
     * @param array<string, mixed> $watchdog
     * @param array<string, mixed> $runtime
     * @param array<int, array<string, mixed>> $groups
     * @return array<int, array<string, mixed>>
     */
    private function buildFindings(string $unitKey, array $hotspots, array $resources, array $watchdog, array $runtime, array $groups): array
    {
        $findings = [];
        foreach ($hotspots as $hotspot) {
            if ($hotspot['wait']['kind'] === 'sleep' || $hotspot['maxWaitMs'] < 5000) {
                continue;
            }
            if ($hotspot['wait']['kind'] === 'socket' && $hotspot['wait']['op'] === 'accept') {
                continue;
            }
            $findings[] = [
                'rule' => 'long-wait',
                'severity' => self::severityOfWait($hotspot['maxWaitMs']),
                'subject' => $hotspot['target'] ?? self::waitKey($hotspot['wait']),
                'evidence' => ['wait' => $hotspot['wait'], 'coroutines' => $hotspot['coroutines'], 'maxWaitMs' => $hotspot['maxWaitMs'], 'avgWaitMs' => $hotspot['avgWaitMs'], 'site' => $hotspot['site'] ?? null, 'sampleIds' => $hotspot['sampleIds']],
            ];
        }
        foreach ($resources as $resource) {
            if (($resource['kind'] ?? null) !== 'channel' || count($resource['waiters'] ?? []) < 2) {
                continue;
            }
            $full = ($resource['capacity'] ?? 0) > 0 && ($resource['length'] ?? 0) >= $resource['capacity'];
            $findings[] = [
                'rule' => $full ? 'channel-producers-blocked' : 'channel-consumers-starving',
                'severity' => count($resource['waiters']) >= 10 ? 'high' : 'medium',
                'subject' => ($resource['label'] ?? null) ?? $resource['id'],
                'evidence' => ['capacity' => $resource['capacity'] ?? null, 'length' => $resource['length'] ?? null, 'waiters' => count($resource['waiters'])],
            ];
        }
        $now = microtime(true);
        foreach ($watchdog['recent'] as $event) {
            if ((float) ($event['at'] ?? 0) >= $now - 60) {
                $findings[] = [
                    'rule' => ($event['type'] ?? 'cpu') === 'syscall' ? 'syscall-blocking' : 'cpu-blocking',
                    'severity' => 'high',
                    'subject' => "unit:{$unitKey}",
                    'evidence' => ['watchdogSeq' => $event['seq'] ?? null, 'blockedMs' => intdiv((int) ($event['blockedNs'] ?? 0), 1000000), 'coroutineId' => $event['coroutineId'] ?? null, 'lastKnownLocation' => $event['lastKnownLocation'] ?? null],
                ];
            }
        }
        $p99 = $runtime['eventLoop']['delay']['p99Ns'] ?? null;
        if ($p99 !== null && $p99 >= 100 * 1000000) {
            $findings[] = ['rule' => 'event-loop-lag', 'severity' => $p99 >= 1000 * 1000000 ? 'high' : 'medium', 'subject' => "unit:{$unitKey}", 'evidence' => ['p99Ms' => intdiv((int) $p99, 1000000)]];
        }
        foreach ($groups as $group) {
            if ($group['count'] >= 10000) {
                $findings[] = ['rule' => 'many-coroutines', 'severity' => 'medium', 'subject' => $group['entry'], 'evidence' => ['count' => $group['count'], 'wait' => $group['wait'], 'p50ElapsedMs' => $group['p50ElapsedMs']]];
            }
        }
        $rank = ['high' => 0, 'medium' => 1, 'low' => 2];
        usort($findings, static fn(array $a, array $b): int => $rank[$a['severity']] <=> $rank[$b['severity']]);

        return $findings;
    }

    /** @param array<string, mixed> $summary */
    private static function entryOf(array $summary): string
    {
        if (($summary['role'] ?? null) === 'main') {
            return 'main';
        }
        $createdBy = $summary['createdBy'] ?? null;
        if ($createdBy === null) {
            return 'unknown';
        }
        if (($createdBy['function'] ?? null) !== null) {
            return $createdBy['function'];
        }

        return self::shortPath($createdBy['file'] ?? '?') . ':' . ($createdBy['line'] ?? '?');
    }

    /** @param array<string, mixed>|null $wait */
    private static function waitKey(?array $wait): string
    {
        if ($wait === null) {
            return 'running';
        }

        return ($wait['kind'] ?? 'none') . (($wait['op'] ?? null) !== null ? ".{$wait['op']}" : '');
    }

    private static function severityOfWait(int $waitMs): string
    {
        return $waitMs >= 30000 ? 'high' : ($waitMs >= 5000 ? 'medium' : 'low');
    }

    public static function guessService(string $address): ?string
    {
        $colon = strrpos($address, ':');
        if ($colon === false) {
            return null;
        }

        return self::PORT_GUESSES[(int) substr($address, $colon + 1)] ?? null;
    }

    private static function shortPath(?string $file): string
    {
        if ($file === null) {
            return '?';
        }
        $slash = strrpos($file, '/');

        return $slash === false ? $file : substr($file, $slash + 1);
    }

    private static function env(string $name): ?string
    {
        $value = getenv($name);

        return is_string($value) && $value !== '' ? $value : null;
    }
}
