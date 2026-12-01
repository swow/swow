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

namespace Swow\Debug\Debugger\Client;

use Throwable;

use function array_shift;
use function array_slice;
use function function_exists;
use function fwrite;
use function get_current_user;
use function getenv;
use function gethostname;
use function implode;
use function in_array;
use function is_array;
use function is_string;
use function json_decode;
use function sprintf;
use function str_contains;
use function str_starts_with;
use function strlen;
use function substr;

use const STDERR;
use const STDOUT;

/**
 * The `sdb` command. Pure PHP: it runs with `php -n`, without the Swow extension and without
 * booting the application, so it works through `kubectl exec <pod> -- php -n vendor/bin/sdb ...`.
 */
final class Cli
{
    public const VERSION = '1.0';

    public const USAGE = <<<'USAGE'
Usage: sdb [options] <command> [arguments]

Commands:
  units                          list the debugger endpoints (one per process/thread)
  snapshot [--all-units]         live snapshot: coroutines, waits, downstreams, hotspots (--json for AI)
  ps [--state S] [--min-elapsed MS] [--label L]
                                 list coroutines
  bt <id>                        stack of a coroutine
  zombies [--window MS]          coroutines that did not switch during the window
  profile [--duration MS] [--interval MS] [--format folded|json]
                                 sample the stacks of the process
  call <method> [<json params>]  send one protocol request and print the result
  repl                           interactive console (old SDB commands)

Options:
  --dir DIR          endpoint directory: unit records and Unix sockets (default: $SWOW_SDB_DIR or <tmp>/swow-sdb)
  --unit PID[:TID]   which unit to talk to when several run
  --socket PATH      connect to this Unix socket
  --tcp HOST:PORT    connect over TCP (when the agent enables it)
  --timeout SECONDS  per request (default 30; 3 per unit with --all-units)
  --json             print raw JSON
  --reason TEXT      why you connect, written to the audit log
  --source-map FILE  JSON {"/container/path": "/host/path"} (default: $SDB_SOURCE_MAP)

Notes:
  Start the process to debug with opcache.optimization_level=0: the opcache optimizer drops
  variables that are never read again and merges statements, so variables and line breakpoints
  may differ from the source. sdb prints a warning when it connects to such a process.

Examples:
  kubectl exec <pod> -- php -n vendor/bin/sdb snapshot --all-units --json
  php vendor/bin/sdb repl --tcp 127.0.0.1:33284

USAGE;

    /** @var array<string, string|bool> */
    private array $options = [];

    /** @var string[] */
    private array $arguments = [];

    private Renderer $renderer;

    private ?StreamClientConnection $connection = null;

    /** @param string[] $argv */
    public static function main(array $argv): int
    {
        return (new self())->run(array_slice($argv, 1));
    }

    /** @param string[] $arguments */
    public function run(array $arguments): int
    {
        try {
            $this->parse($arguments);
        } catch (ClientException $exception) {
            fwrite(STDERR, $exception->getMessage() . "\n\n" . self::USAGE);

            return 2;
        }
        $this->renderer = new Renderer(is_string($this->options['source-map'] ?? null) ? $this->options['source-map'] : null);
        $command = array_shift($this->arguments) ?? 'help';
        try {
            return $this->dispatch($command);
        } catch (ClientException $exception) {
            if (isset($this->options['json'])) {
                fwrite(STDOUT, Renderer::json(['error' => ['code' => $exception->getErrorCode(), 'message' => $exception->getMessage(), 'data' => $exception->getData()]]));
            }
            fwrite(STDERR, "sdb: {$exception->getMessage()}\n");

            return 1;
        } catch (Throwable $throwable) {
            fwrite(STDERR, "sdb: {$throwable->getMessage()}\n");

            return 1;
        }
    }

    private function dispatch(string $command): int
    {
        switch ($command) {
            case 'help':
            case '--help':
            case '-h':
                fwrite(STDOUT, self::USAGE);

                return 0;
            case 'version':
            case '--version':
                fwrite(STDOUT, 'sdb ' . self::VERSION . "\n");

                return 0;
            case 'units':
                $units = Endpoints::listUnits($this->option('dir'));
                if ($this->json()) {
                    $this->out(Renderer::json($units));
                } else {
                    $rows = [];
                    foreach ($units as $unit) {
                        $addresses = [];
                        foreach ($unit['transports'] ?? [] as $transport) {
                            $addresses[] = "{$transport['type']}:{$transport['address']}";
                        }
                        $rows[] = ['pid' => $unit['pid'], 'thread' => $unit['threadId'] ?? 0, 'worker' => $unit['workerId'] ?? null, 'role' => $unit['role'] ?? null, 'level' => $unit['level'] ?? null, 'alive' => $unit['alive'], 'endpoints' => implode(' ', $addresses)];
                    }
                    $this->out($this->renderer->table($rows));
                }

                return 0;
            case 'snapshot':
                $snapshot = isset($this->options['all-units']) ? $this->snapshotAllUnits() : $this->connect()->call('snapshot.get', $this->limits());
                $this->out($this->json() ? Renderer::json($snapshot) : self::summarizeSnapshot($snapshot, $this->renderer));

                return 0;
            case 'ps':
                $params = ['include' => ['topFrame'], 'limit' => 1000];
                foreach (['state' => 'state', 'label' => 'label'] as $option => $param) {
                    if ($this->option($option) !== null) {
                        $params[$param] = $this->option($option);
                    }
                }
                if ($this->option('min-elapsed') !== null) {
                    $params['minElapsedMs'] = (int) $this->option('min-elapsed');
                }
                $result = $this->connect()->call('coroutine.list', $params);
                if ($this->json()) {
                    $this->out(Renderer::json($result));
                } else {
                    $this->out($this->repl()->renderCoroutines($result['items']));
                }

                return 0;
            case 'bt':
                $id = $this->requireArgument('coroutine id');
                if ($this->json()) {
                    $this->out(Renderer::json($this->connect()->call('coroutine.get', ['id' => (int) $id])));
                } else {
                    $this->repl()->execute("coroutine {$id}");
                }

                return 0;
            case 'zombies':
                $result = $this->connect()->call('coroutine.zombies', ['windowMs' => (int) ($this->option('window') ?? 5000)]);
                $this->out($this->json() ? Renderer::json($result) : $this->renderer->table(self::zombieRows($result['items'], $this->renderer)));

                return 0;
            case 'profile':
                $params = ['durationMs' => (int) ($this->option('duration') ?? 5000), 'intervalMs' => (int) ($this->option('interval') ?? 10)];
                $connection = $this->connect((float) ($params['durationMs'] / 1000) + 30);
                $result = $connection->call('profile.sample', $params);
                $format = $this->option('format') ?? ($this->json() ? 'json' : 'folded');
                $this->out($format === 'json' ? Renderer::json($result) : implode("\n", $result['folded']) . "\n");

                return 0;
            case 'call':
                $method = $this->requireArgument('method');
                $params = [];
                if (isset($this->arguments[0])) {
                    $params = json_decode($this->arguments[0], true);
                    if (!is_array($params)) {
                        throw new ClientException('Parameters must be a JSON object', 'InvalidParams');
                    }
                }
                $this->out(Renderer::json($this->connect()->call($method, $params)));

                return 0;
            case 'repl':
                $connection = $this->connect(null, ['*']);
                (new Repl($connection, new StdioReplIo(), $this->renderer))->run();
                $connection->close();

                return 0;
            default:
                throw new ClientException("Unknown command '{$command}', see `sdb help`", 'UnknownCommand');
        }
    }

    /** @param string[] $events */
    private function connect(?float $timeout = null, array $events = []): StreamClientConnection
    {
        if ($this->connection !== null) {
            return $this->connection;
        }
        $address = Endpoints::resolve($this->option('socket'), $this->option('tcp'), $this->option('unit'), $this->option('dir'));
        $connection = new StreamClientConnection($address, $timeout ?? (float) ($this->option('timeout') ?? 30));
        $result = $connection->initialize($this->clientInfo() + ['events' => $events]);
        foreach ((array) ($result['warnings'] ?? []) as $warning) {
            fwrite(STDERR, "sdb: warning: {$warning}\n");
        }

        return $this->connection = $connection;
    }

    private function repl(): Repl
    {
        return new Repl($this->connect(), new class implements ReplIoInterface {
            public function readLine(string $prompt, ClientConnectionInterface $connection, callable $onEvents): ?string
            {
                return null;
            }

            public function write(string $text): void
            {
                fwrite(STDOUT, $text);
            }

            public function isTty(): bool
            {
                return false;
            }
        }, $this->renderer);
    }

    /**
     * Snapshot every alive unit and merge them: units are concatenated, graph nodes are merged by id
     * (downstreams shared by several units become one node), edges and findings are concatenated.
     * A unit that does not answer in time is reported with responsive=false instead of failing the call.
     *
     * @return array<string, mixed>
     */
    private function snapshotAllUnits(): array
    {
        $timeout = (float) ($this->option('timeout') ?? 3);
        $merged = ['schema' => 'swow.sdb.snapshot/1', 'capturedAt' => null, 'host' => null, 'units' => [], 'graph' => ['nodes' => [], 'edges' => [], 'findings' => []]];
        $nodes = [];
        foreach (Endpoints::listUnits($this->option('dir')) as $unit) {
            if (!$unit['alive']) {
                continue;
            }
            try {
                $connection = new StreamClientConnection($unit['address'], $timeout);
                $connection->initialize($this->clientInfo());
                $snapshot = $connection->call('snapshot.get', $this->limits());
                $connection->close();
            } catch (ClientException $exception) {
                $merged['units'][] = ['unit' => $unit, 'responsive' => false, 'error' => $exception->getMessage()];
                continue;
            }
            $merged['capturedAt'] ??= $snapshot['capturedAt'];
            $merged['host'] ??= $snapshot['host'];
            foreach ($snapshot['units'] as $item) {
                $merged['units'][] = $item;
            }
            foreach ($snapshot['graph']['nodes'] as $node) {
                $nodes[$node['id']] ??= $node;
            }
            foreach (['edges', 'findings'] as $key) {
                foreach ($snapshot['graph'][$key] as $item) {
                    $merged['graph'][$key][] = $item;
                }
            }
        }
        if ($merged['units'] === []) {
            throw new ClientException('No running SDB unit in ' . ($this->option('dir') ?? Endpoints::getDefaultDirectory()), 'UnitNotFound');
        }
        foreach ($nodes as $node) {
            $merged['graph']['nodes'][] = $node;
        }

        return $merged;
    }

    /**
     * A screenful for people; AIs should use --json.
     *
     * @param array<string, mixed> $snapshot
     */
    public static function summarizeSnapshot(array $snapshot, Renderer $renderer): string
    {
        $out = [];
        foreach ($snapshot['units'] as $unit) {
            $info = $unit['unit'];
            if (!($unit['responsive'] ?? true)) {
                $out[] = "== pid {$info['pid']}: NOT RESPONDING ({$unit['error']})";
                continue;
            }
            $runtime = $unit['runtime'];
            $states = [];
            foreach ($runtime['coroutines']['byState'] as $state => $count) {
                $states[] = "{$state} {$count}";
            }
            $out[] = sprintf(
                '== pid %d thread %d%s: %d coroutines (%s), memory %.1f MB, captured in %.1f ms%s',
                $info['pid'],
                $info['threadId'],
                ($info['role'] ?? null) !== null ? " ({$info['role']})" : '',
                $runtime['coroutines']['total'],
                implode(', ', $states),
                $runtime['memory']['usage'] / 1048576,
                $unit['captureCostMs'],
                $unit['truncated'] ? ', truncated' : ''
            );
            $rows = [];
            foreach (array_slice($unit['coroutineGroups'], 0, 10) as $group) {
                $rows[] = ['count' => $group['count'], 'created at' => $group['entry'], 'doing' => $group['wait'], 'label' => $group['label'] ?? '', 'max age' => $group['maxElapsedMs'] . 'ms'];
            }
            $out[] = "Coroutine groups:\n" . $renderer->table($rows);
            if ($unit['hotspots'] !== []) {
                $rows = [];
                foreach (array_slice($unit['hotspots'], 0, 10) as $hotspot) {
                    $rows[] = ['coroutines' => $hotspot['coroutines'], 'waiting' => $hotspot['wait']['kind'] . ($hotspot['wait']['op'] !== null ? ".{$hotspot['wait']['op']}" : ''), 'on' => $hotspot['target'] ?? '', 'max' => $hotspot['maxWaitMs'] . 'ms', 'avg' => $hotspot['avgWaitMs'] . 'ms', 'site' => $hotspot['site'] ?? ''];
                }
                $out[] = "Waiting hotspots:\n" . $renderer->table($rows);
            }
        }
        $downstreams = [];
        foreach ($snapshot['graph']['nodes'] as $node) {
            if ($node['type'] === 'downstream') {
                $downstreams[$node['id']] = ['downstream' => $node['label'], 'confidence' => $node['confidence'], 'connections' => 0, 'waiting' => 0, 'max wait' => 0];
            }
        }
        foreach ($snapshot['graph']['edges'] as $edge) {
            if (isset($downstreams[$edge['to']])) {
                $downstreams[$edge['to']]['connections'] += $edge['metrics']['connections'];
                $downstreams[$edge['to']]['waiting'] += $edge['metrics']['waiting'];
                $downstreams[$edge['to']]['max wait'] = max($downstreams[$edge['to']]['max wait'], $edge['metrics']['maxWaitMs']);
            }
        }
        if ($downstreams !== []) {
            $out[] = "Downstreams:\n" . $renderer->table(array_values($downstreams));
        }
        if ($snapshot['graph']['findings'] !== []) {
            $lines = [];
            foreach ($snapshot['graph']['findings'] as $finding) {
                $lines[] = "  [{$finding['severity']}] {$finding['rule']} {$finding['subject']} " . Renderer::json($finding['evidence'], false);
            }
            $out[] = "Findings:\n" . implode('', $lines);
        } else {
            $out[] = 'Findings: none';
        }

        return implode("\n", $out) . "\n";
    }

    /**
     * @param array<int, array<string, mixed>> $items
     * @return array<int, array<string, mixed>>
     */
    private static function zombieRows(array $items, Renderer $renderer): array
    {
        $rows = [];
        foreach ($items as $item) {
            $rows[] = ['id' => $item['id'], 'state' => $item['state'], 'elapsed' => $item['elapsedMs'] . 'ms', 'executing' => $item['topFrame']['function'] ?? '', 'position' => isset($item['topFrame']) ? $renderer->position($item['topFrame']) : ''];
        }

        return $rows;
    }

    /** @return array<string, mixed> */
    private function limits(): array
    {
        $limits = [];
        foreach (['coroutines' => 'coroutines', 'frames' => 'frames', 'resources' => 'resources', 'groups' => 'groups', 'edges' => 'edges', 'budget-ms' => 'budgetMs'] as $option => $limit) {
            if ($this->option($option) !== null) {
                $limits[$limit] = (int) $this->option($option);
            }
        }

        return $limits === [] ? [] : ['limits' => $limits];
    }

    /** @return array<string, mixed> */
    private function clientInfo(): array
    {
        $user = getenv('USER') ?: (function_exists('get_current_user') ? get_current_user() : null);

        return [
            'client' => ['name' => 'sdb-cli', 'version' => self::VERSION, 'user' => $user ? "{$user}@" . (gethostname() ?: '?') : null],
            'reason' => $this->option('reason'),
        ];
    }

    /** @param string[] $arguments */
    private function parse(array $arguments): void
    {
        $flags = ['json', 'all-units'];
        while ($arguments !== []) {
            $argument = array_shift($arguments);
            if (str_starts_with($argument, '--') && strlen($argument) > 2) {
                $name = substr($argument, 2);
                $value = null;
                if (str_contains($name, '=')) {
                    [$name, $value] = explode('=', $name, 2);
                }
                if (in_array($name, $flags, true)) {
                    $this->options[$name] = true;
                    continue;
                }
                if ($value === null) {
                    if ($arguments === []) {
                        throw new ClientException("Option --{$name} needs a value", 'InvalidParams');
                    }
                    $value = array_shift($arguments);
                }
                $this->options[$name] = $value;
                continue;
            }
            $this->arguments[] = $argument;
        }
    }

    private function option(string $name): ?string
    {
        $value = $this->options[$name] ?? null;

        return is_string($value) ? $value : null;
    }

    private function json(): bool
    {
        return isset($this->options['json']);
    }

    private function requireArgument(string $what): string
    {
        return array_shift($this->arguments) ?? throw new ClientException("Missing {$what}", 'InvalidParams');
    }

    private function out(string $text): void
    {
        fwrite(STDOUT, $text);
    }
}
