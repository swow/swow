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

use function count;
use function ctype_digit;
use function date;
use function explode;
use function implode;
use function intdiv;
use function is_numeric;
use function microtime;
use function preg_split;
use function sprintf;
use function str_starts_with;
use function strrpos;
use function strtolower;
use function substr;
use function trim;

/**
 * Interactive console with the commands and aliases of the old SDB, translated to protocol calls.
 *
 * The REPL keeps what the protocol does not: the selected coroutine and frame, the last command
 * (an empty line repeats it) and the list position. Commands without a selected coroutine that
 * need one evaluate in a fresh coroutine instead (so `p 21 * 2` works right after connecting).
 */
final class Repl
{
    public const ALIASES = [
        'co' => 'coroutine',
        'bt' => 'backtrace',
        'f' => 'frame',
        'b' => 'breakpoint',
        'break' => 'breakpoint',
        'd' => 'delete',
        'n' => 'next',
        's' => 'step',
        'step_in' => 'step',
        'out' => 'finish',
        'c' => 'continue',
        'l' => 'list',
        'p' => 'print',
        'z' => 'zombie',
        'q' => 'quit',
        'exit' => 'quit',
        'h' => 'help',
        '?' => 'help',
    ];

    public const COMMANDS = [
        'ps' => 'list coroutines',
        'coroutine <id>' => 'select a coroutine and show its stack',
        'attach <id>' => 'pause a coroutine (only it) and select it',
        'backtrace' => 'show the stack of the selected coroutine',
        'frame <n>' => 'select a frame',
        'list [lines]' => 'show the following source lines',
        'breakpoint <file:line|function> [if <cond>]' => 'add a breakpoint, without argument list them',
        'log <file:line> <template>' => 'add a log point, e.g. log Foo.php:12 user={userId}',
        'delete [id]' => 'remove a breakpoint, without argument remove all of this session',
        'next / step / finish' => 'step over / into / out in the selected coroutine',
        'continue' => 'resume the selected coroutine',
        'print <expr>' => 'evaluate in the selected frame (in a new coroutine when none is selected)',
        'exec <expr>' => 'evaluate in a new coroutine, where IO is allowed',
        'vars' => 'variables of the selected frame',
        'zombie <seconds>' => 'coroutines that did not switch during the window',
        'kill <id...>' => 'kill coroutines',
        'killall' => 'kill every coroutine but the debugger',
        'snapshot' => 'summary of the live snapshot',
        'runtime' => 'runtime information',
        'elevate <level> <reason>' => 'raise the session level (when the agent requires elevation)',
        'shutdown' => 'kill every coroutine and exit the process',
        'clear' => 'clear the screen',
        'quit' => 'leave',
    ];

    private ?int $coroutineId = null;

    private int $frameIndex = 0;

    private string $lastLine = '';

    private ?string $listFile = null;

    private int $listLine = 0;

    private Renderer $renderer;

    public function __construct(
        private ClientConnectionInterface $connection,
        private ReplIoInterface $io,
        ?Renderer $renderer = null,
        private bool $inProcess = false,
    ) {
        $this->renderer = $renderer ?? new Renderer();
    }

    public function run(): void
    {
        $this->io->write("SDB (Swow Debugger), type 'help' for commands\n");
        while (true) {
            $line = $this->io->readLine('sdb> ', $this->connection, function (array $events): void {
                $this->printEvents($events);
            });
            if ($line === null) {
                if ($this->inProcess) {
                    return;
                }
                $this->io->write("\n");

                return;
            }
            if (!$this->execute($line)) {
                return;
            }
        }
    }

    /** Run one command line; false means leave the REPL */
    public function execute(string $line): bool
    {
        $line = trim($line);
        if ($line === '') {
            $line = $this->lastLine;
            if ($line === '') {
                return true;
            }
        }
        $this->lastLine = $line;
        $parts = preg_split('/\s+/', $line, 2);
        $command = strtolower($parts[0]);
        $command = self::ALIASES[$command] ?? $command;
        $rest = trim($parts[1] ?? '');
        try {
            $continue = $this->dispatch($command, $rest);
        } catch (ClientException $exception) {
            $this->io->write("Error ({$exception->getErrorCode()}): {$exception->getMessage()}\n");
            $continue = true;
        } catch (Throwable $throwable) {
            $this->io->write("Error: {$throwable->getMessage()}\n");
            $continue = true;
        }
        $this->printEvents($this->connection->takeEvents());

        return $continue;
    }

    private function dispatch(string $command, string $rest): bool
    {
        switch ($command) {
            case 'ps':
                $this->ps();
                break;
            case 'coroutine':
                $this->select($this->requireId($rest));
                $this->backtrace();
                break;
            case 'attach':
                $id = $this->requireId($rest);
                $result = $this->connection->call('coroutine.pause', ['id' => $id]);
                $this->select($id);
                $this->io->write($result['paused'] ? "Coroutine#{$id} paused\n" : "Coroutine#{$id} will pause when it wakes up\n");
                foreach ($result['holds'] ?? [] as $hold) {
                    $this->io->write("  note: it holds {$hold['id']}" . ($hold['label'] ? " ({$hold['label']})" : '') . ($hold['peer'] ? " -> {$hold['peer']}" : '') . "\n");
                }
                if ($result['paused']) {
                    $this->backtrace();
                }
                break;
            case 'backtrace':
                $this->backtrace();
                break;
            case 'frame':
                if (!ctype_digit($rest)) {
                    throw new ClientException('Frame index must be numeric', 'InvalidParams');
                }
                $this->frameIndex = (int) $rest;
                $this->backtrace();
                break;
            case 'list':
                $this->listFollowing($rest === '' ? 8 : (int) $rest);
                break;
            case 'breakpoint':
                $this->breakpoint($rest);
                break;
            case 'log':
                $this->logpoint($rest);
                break;
            case 'delete':
                if ($rest === '') {
                    $result = $this->connection->call('breakpoint.clear');
                    $this->io->write("Removed {$result['removed']} breakpoint(s)\n");
                } else {
                    $result = $this->connection->call('breakpoint.remove', ['breakpointId' => (int) $rest]);
                    $this->io->write($result['removed'] ? "Removed breakpoint #{$rest}\n" : "No breakpoint #{$rest}\n");
                }
                break;
            case 'info':
                $this->breakpoint('');
                break;
            case 'next':
            case 'step':
            case 'finish':
                $this->step(['next' => 'over', 'step' => 'into', 'finish' => 'out'][$command]);
                break;
            case 'continue':
                $id = $this->requireSelected();
                $this->connection->call('coroutine.resume', ['id' => $id]);
                $this->io->write("Coroutine#{$id} continues to run...\n");
                break;
            case 'print':
                $this->evaluate($rest, false);
                break;
            case 'exec':
                $this->evaluate($rest, true);
                break;
            case 'vars':
                $result = $this->connection->call('frame.variables', ['coroutineId' => $this->requireSelected(), 'frame' => $this->frameIndex]);
                $this->io->write($this->renderer->value($result['value']));
                break;
            case 'zombie':
                $seconds = $rest === '' ? 1.0 : (float) $rest;
                $this->io->write("Scanning zombie coroutines ({$seconds}s)...\n");
                $result = $this->connection->call('coroutine.zombies', ['windowMs' => (int) ($seconds * 1000)]);
                $this->io->write($this->renderCoroutines($result['items']));
                break;
            case 'kill':
                $ids = [];
                foreach (preg_split('/\s+/', $rest) ?: [] as $id) {
                    if (is_numeric($id)) {
                        $ids[] = (int) $id;
                    }
                }
                if ($ids === []) {
                    throw new ClientException('Required coroutine id', 'InvalidParams');
                }
                $result = $this->connection->call('coroutine.kill', ['ids' => $ids]);
                foreach ($result['killed'] as $id) {
                    $this->io->write("Coroutine#{$id} killed\n");
                }
                foreach ($result['missing'] as $id) {
                    $this->io->write("Coroutine#{$id} not exists\n");
                }
                break;
            case 'killall':
                $result = $this->connection->call('coroutine.killAll');
                $this->io->write("{$result['killed']} coroutine(s) killed\n");
                break;
            case 'shutdown':
                $this->connection->call('process.shutdown');
                $this->io->write("Process is shutting down\n");

                return false;
            case 'snapshot':
                $this->io->write(Cli::summarizeSnapshot($this->connection->call('snapshot.get'), $this->renderer));
                break;
            case 'runtime':
                $this->io->write(Renderer::json($this->connection->call('runtime.info')));
                break;
            case 'elevate':
                $parts = preg_split('/\s+/', $rest, 2) ?: [];
                if (count($parts) < 2) {
                    throw new ClientException('Usage: elevate <inspect|control> <reason>', 'InvalidParams');
                }
                $result = $this->connection->call('session.elevate', ['level' => $parts[0], 'reason' => $parts[1]]);
                $this->io->write(sprintf("Level %s until %s\n", $result['level'], date('H:i:s', (int) $result['expiresAt'])));
                break;
            case 'clear':
                if ($this->io->isTty()) {
                    $this->io->write("\033c");
                }
                break;
            case 'quit':
                if ($this->inProcess) {
                    $this->io->write("This console belongs to the process and can not quit; use `shutdown` to end the process\n");

                    return true;
                }

                return false;
            case 'help':
                $rows = [];
                foreach (self::COMMANDS as $usage => $description) {
                    $name = explode(' ', $usage)[0];
                    $aliases = [];
                    foreach (self::ALIASES as $alias => $target) {
                        if ($target === $name) {
                            $aliases[] = $alias;
                        }
                    }
                    $rows[] = ['command' => $usage, 'alias' => implode(', ', $aliases), 'description' => $description];
                }
                $this->io->write($this->renderer->table($rows));
                break;
            default:
                throw new ClientException("Unknown command '{$command}', type 'help'", 'UnknownCommand');
        }

        return true;
    }

    private function ps(): void
    {
        $result = $this->connection->call('coroutine.list', ['include' => ['topFrame'], 'limit' => 1000]);
        $this->io->write($this->renderCoroutines($result['items']));
        if ($result['nextCursor'] !== null) {
            $this->io->write("... {$result['total']} coroutines in total\n");
        }
    }

    /** @param array<int, array<string, mixed>> $items */
    public function renderCoroutines(array $items): string
    {
        $rows = [];
        foreach ($items as $item) {
            $wait = $item['wait'] ?? null;
            $rows[] = [
                'id' => $item['id'],
                'state' => $item['state'],
                'label' => $item['label'] ?? '',
                'switches' => $item['switches'],
                'elapsed' => self::duration((int) $item['elapsedMs']),
                'waiting' => $wait === null ? '' : $wait['kind'] . ($wait['op'] !== null ? ".{$wait['op']}" : '') . (isset($wait['durationMs']) ? ' ' . self::duration((int) $wait['durationMs']) : '') . (isset($wait['label']) ? " {$wait['label']}" : (isset($wait['peer']) ? " {$wait['peer']}" : '')),
                'executing' => $item['topFrame']['function'] ?? '',
                'position' => isset($item['topFrame']) ? $this->renderer->position($item['topFrame']) : '',
            ];
        }

        return $this->renderer->table($rows);
    }

    private function backtrace(): void
    {
        $id = $this->requireSelected();
        $result = $this->connection->call('coroutine.get', ['id' => $id]);
        $wait = $result['wait'] ?? null;
        $state = $result['state'] . (($result['debug']['paused'] ?? false) ? ' (paused)' : '') . ($wait !== null ? " on {$wait['kind']}" . ($wait['op'] !== null ? ".{$wait['op']}" : '') : '');
        $this->io->write("Coroutine#{$id} {$state}\n");
        $frames = $result['frames'];
        if ($this->frameIndex >= count($frames)) {
            $this->frameIndex = 0;
        }
        $this->io->write($this->renderer->frames($frames, $this->frameIndex));
        $frame = $frames[$this->frameIndex] ?? null;
        if ($frame !== null && $frame['file'] !== null) {
            $this->showSource($frame['file'], (int) $frame['line'], 4, 4);
        }
    }

    private function showSource(string $file, int $line, int $before, int $after): void
    {
        try {
            $source = $this->connection->call('source.get', ['file' => $file, 'line' => $line, 'before' => $before, 'after' => $after]);
        } catch (ClientException) {
            return;
        }
        $this->listFile = $file;
        $this->listLine = $line + $after;
        $this->io->write($this->renderer->source($source, $line));
    }

    private function listFollowing(int $lines): void
    {
        if ($this->listFile === null) {
            throw new ClientException('No source file was selected', 'InvalidParams');
        }
        $source = $this->connection->call('source.get', ['file' => $this->listFile, 'line' => $this->listLine + 1, 'before' => 0, 'after' => $lines - 1]);
        $this->listLine += $lines;
        $this->io->write($this->renderer->source($source, -1));
    }

    private function breakpoint(string $rest): void
    {
        if ($rest === '') {
            $result = $this->connection->call('breakpoint.list');
            if (!($result['engine']['available'] ?? false)) {
                $this->io->write('Breakpoint engine unavailable: ' . ($result['engine']['reason'] ?? 'unknown') . "\n");
            }
            $rows = [];
            foreach ($result['items'] as $item) {
                $spec = $item['spec'] ?? [];
                $rows[] = [
                    'id' => $item['breakpointId'],
                    'where' => isset($spec['file']) ? $this->renderer->path($spec['file']) . ':' . ($item['line'] ?? $spec['line'] ?? '?') : ($spec['function'] ?? $spec['exception'] ?? ''),
                    'action' => $spec['action'] ?? 'pause',
                    'condition' => $spec['condition'] ?? '',
                    'hits' => $item['hitCount'] ?? 0,
                    'verified' => $item['verified'] ?? false,
                    'session' => $item['sessionId'] ?? 'code',
                ];
            }
            $this->io->write($this->renderer->table($rows));

            return;
        }
        $condition = null;
        $ifAt = strrpos($rest, ' if ');
        if ($ifAt !== false) {
            $condition = trim(substr($rest, $ifAt + 4));
            $rest = trim(substr($rest, 0, $ifAt));
        }
        $spec = self::parseLocation($rest);
        if ($condition !== null) {
            $spec['condition'] = $condition;
        }
        $this->reportBreakpoint($this->connection->call('breakpoint.set', $spec));
    }

    private function logpoint(string $rest): void
    {
        $parts = preg_split('/\s+/', $rest, 2) ?: [];
        if (count($parts) < 2) {
            throw new ClientException('Usage: log <file:line|function> <template>', 'InvalidParams');
        }
        $spec = self::parseLocation($parts[0]) + ['action' => 'log', 'log' => ['template' => $parts[1], 'maxHits' => 100]];
        $this->reportBreakpoint($this->connection->call('breakpoint.set', $spec));
    }

    /** @param array<string, mixed> $result */
    private function reportBreakpoint(array $result): void
    {
        $where = $result['file'] !== null ? $this->renderer->path($result['file']) . ':' . ($result['line'] ?? '?') : '';
        $this->io->write("Breakpoint #{$result['breakpointId']} {$where}" . ($result['verified'] ? '' : ' (not verified' . ($result['message'] ? ": {$result['message']}" : '') . ')') . "\n");
    }

    private function step(string $kind): void
    {
        $id = $this->requireSelected();
        $this->connection->call('coroutine.step', ['id' => $id, 'kind' => $kind]);
        $deadline = microtime(true) + 30;
        while (($remaining = $deadline - microtime(true)) > 0) {
            $event = $this->connection->waitEvent($remaining);
            if ($event === null) {
                break;
            }
            if (($event['topic'] ?? null) === 'coroutine.paused' && ($event['data']['coroutineId'] ?? null) === $id) {
                $this->frameIndex = 0;
                $this->backtrace();

                return;
            }
            $this->printEvents([$event]);
        }
        $this->io->write("Coroutine#{$id} has not stopped yet (it may be waiting); its stop will be reported\n");
    }

    private function evaluate(string $expression, bool $newCoroutine): void
    {
        if ($expression === '') {
            throw new ClientException('No expression', 'InvalidParams');
        }
        $render = ['style' => 'var_dump'];
        if ($newCoroutine || $this->coroutineId === null) {
            $result = $this->connection->call('coroutine.execute', ['expression' => $expression, 'render' => $render]);
        } else {
            $result = $this->connection->call('coroutine.evaluate', ['id' => $this->coroutineId, 'frame' => $this->frameIndex, 'expression' => $expression, 'render' => $render]);
        }
        $this->io->write($this->renderer->value($result['value']));
    }

    /** @param array<int, array<string, mixed>> $events */
    private function printEvents(array $events): void
    {
        foreach ($events as $event) {
            $data = $event['data'] ?? [];
            $dropped = isset($event['dropped']) ? " ({$event['dropped']} earlier events dropped)" : '';
            switch ($event['topic'] ?? '') {
                case 'coroutine.paused':
                    $where = $this->renderer->position($data['frame'] ?? []);
                    $why = $data['breakpointId'] !== null ? "breakpoint #{$data['breakpointId']}" : ($data['reason'] ?? 'pause');
                    $this->io->write("[paused] Coroutine#{$data['coroutineId']} at {$where} ({$why}){$dropped}\n");
                    break;
                case 'logpoint':
                    $this->io->write("[log #{$data['breakpointId']}] Coroutine#{$data['coroutineId']} " . $this->renderer->position($data['frame'] ?? []) . ": {$data['message']}{$dropped}\n");
                    break;
                default:
                    $this->io->write("[{$event['topic']}] " . Renderer::json($data, false));
            }
        }
    }

    private function select(int $id): void
    {
        $this->coroutineId = $id;
        $this->frameIndex = 0;
    }

    private function requireSelected(): int
    {
        return $this->coroutineId ?? throw new ClientException('No coroutine selected, use `coroutine <id>` or `attach <id>`', 'InvalidParams');
    }

    private function requireId(string $rest): int
    {
        if (!ctype_digit($rest)) {
            throw new ClientException('Coroutine id must be numeric', 'InvalidParams');
        }

        return (int) $rest;
    }

    /**
     * "Foo.php:12", "/path/Foo.php:12", "func", "Class::method", "exception:RuntimeException"
     *
     * @return array<string, mixed>
     */
    public static function parseLocation(string $location): array
    {
        if (str_starts_with($location, 'exception:')) {
            return ['kind' => 'exception', 'exceptionClass' => substr($location, 10)];
        }
        $colon = strrpos($location, ':');
        if ($colon !== false && $colon > 0 && $location[$colon - 1] !== ':' && ctype_digit(substr($location, $colon + 1))) {
            return ['kind' => 'line', 'file' => substr($location, 0, $colon), 'line' => (int) substr($location, $colon + 1)];
        }

        return ['kind' => 'function', 'function' => $location];
    }

    private static function duration(int $milliseconds): string
    {
        if ($milliseconds < 1000) {
            return "{$milliseconds}ms";
        }
        if ($milliseconds < 60000) {
            return sprintf('%.1fs', $milliseconds / 1000);
        }

        return sprintf('%dm%02ds', intdiv($milliseconds, 60000), intdiv($milliseconds % 60000, 1000));
    }
}
