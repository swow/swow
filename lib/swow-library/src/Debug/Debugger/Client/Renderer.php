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

use function array_keys;
use function explode;
use function file_exists;
use function file_get_contents;
use function function_exists;
use function getenv;
use function implode;
use function is_array;
use function is_bool;
use function is_float;
use function is_int;
use function is_string;
use function json_decode;
use function json_encode;
use function max;
use function mb_strlen;
use function str_repeat;
use function str_replace;
use function strlen;
use function var_export;

use const JSON_PRETTY_PRINT;
use const JSON_UNESCAPED_SLASHES;
use const JSON_UNESCAPED_UNICODE;
use const STR_PAD_LEFT;

/**
 * Human-readable output of the client: tables, values, frames.
 *
 * The agent only returns data; every table or color lives here. Paths are mapped with
 * SDB_SOURCE_MAP (a JSON file of {"/container/path": "/host/path"}), so the protocol keeps
 * the real paths of the debugged process while a person sees paths on their own machine.
 */
final class Renderer
{
    /** @var array<string, string> */
    private array $sourceMap = [];

    public function __construct(?string $sourceMapFile = null)
    {
        $sourceMapFile ??= getenv('SDB_SOURCE_MAP') ?: null;
        if (is_string($sourceMapFile) && file_exists($sourceMapFile)) {
            $map = json_decode((string) file_get_contents($sourceMapFile), true);
            if (is_array($map)) {
                foreach ($map as $from => $to) {
                    $this->sourceMap[(string) $from] = (string) $to;
                }
            }
        }
    }

    public function path(?string $path): string
    {
        if ($path === null) {
            return '<internal>';
        }
        if ($this->sourceMap === []) {
            return $path;
        }

        return str_replace(array_keys($this->sourceMap), $this->sourceMap, $path);
    }

    /** @param array<int, array<string, mixed>> $rows */
    public function table(array $rows): string
    {
        if ($rows === []) {
            return "(none)\n";
        }
        $widths = [];
        $cells = [];
        foreach ($rows as $index => $row) {
            foreach ($row as $column => $value) {
                $text = self::cell($value);
                $cells[$index][$column] = $text;
                $widths[$column] = max($widths[$column] ?? self::width((string) $column), self::width($text));
            }
        }
        $line = '+';
        $header = '|';
        foreach ($widths as $column => $width) {
            $line .= str_repeat('-', $width + 2) . '+';
            $header .= ' ' . self::pad((string) $column, $width) . ' |';
        }
        $out = [$line, $header, $line];
        foreach ($cells as $row) {
            $text = '|';
            foreach ($widths as $column => $width) {
                $text .= ' ' . self::pad($row[$column] ?? '', $width) . ' |';
            }
            $out[] = $text;
        }
        $out[] = $line;

        return implode("\n", $out) . "\n";
    }

    /** @param array<int, array<string, mixed>> $frames */
    public function frames(array $frames, ?int $current = null): string
    {
        $rows = [];
        foreach ($frames as $frame) {
            $rows[] = [
                '' => $current !== null && $frame['index'] === $current ? '>' : '',
                '#' => $frame['index'],
                'function' => $frame['function'] ?? '{main}',
                'position' => $this->position($frame),
            ];
        }

        return $this->table($rows);
    }

    /** @param array<string, mixed> $frame */
    public function position(array $frame): string
    {
        if (($frame['file'] ?? null) === null) {
            return '<internal>';
        }

        return $this->path($frame['file']) . ':' . ($frame['line'] ?? '?');
    }

    /** @param array<string, mixed> $source result of source.get */
    public function source(array $source, ?int $highlight = null): string
    {
        $out = [$this->path($source['file'])];
        foreach ($source['lines'] as $line) {
            $marker = $line['line'] === ($highlight ?? $source['line']) ? '>' : ' ';
            $out[] = "{$marker} " . str_pad((string) $line['line'], 5, ' ', STR_PAD_LEFT) . " | {$line['content']}";
        }

        return implode("\n", $out) . "\n";
    }

    /**
     * Text of a rendered value: var_dump text as is, structured trees as an indented dump.
     *
     * @param array<string, mixed> $node
     */
    public function value(array $node, int $indent = 0): string
    {
        if (($node['type'] ?? null) === 'text') {
            return (string) $node['value'];
        }

        return $this->node($node, $indent) . "\n";
    }

    /** @param array<string, mixed> $node */
    private function node(array $node, int $indent): string
    {
        $pad = str_repeat('  ', $indent);
        $type = $node['type'] ?? '?';
        if (!empty($node['redacted'])) {
            return '[redacted]';
        }
        switch ($type) {
            case 'null':
                return 'null';
            case 'bool':
                return $node['value'] ? 'true' : 'false';
            case 'int':
            case 'float':
                return var_export($node['value'], true);
            case 'string':
                return var_export($node['value'], true) . (!empty($node['truncated']) ? "... ({$node['length']} bytes)" : '');
            case 'resource':
                return "resource({$node['resourceType']})";
            case 'array':
            case 'map':
            case 'object':
                if ($type === 'object') {
                    $head = "{$node['class']}#{$node['id']}";
                    if (isset($node['case'])) {
                        return "{$head}::{$node['case']}";
                    }
                    if (!empty($node['recursion'])) {
                        return "{$head} *RECURSION*";
                    }
                } else {
                    $head = $type === 'map' ? '' : "array({$node['count']})";
                }
                $children = $node['children'] ?? null;
                if ($children === null) {
                    return $head . (!empty($node['truncated']) ? ' {...}' : ($type === 'object' ? ' {}' : ' []'));
                }
                $lines = [];
                foreach ($children as $child) {
                    $visibility = isset($child['visibility']) && $child['visibility'] !== 'public' ? "{$child['visibility']} " : '';
                    $name = $type === 'map' ? "\${$child['name']}" : $child['name'];
                    $lines[] = "{$pad}  {$visibility}{$name} => " . $this->node($child['value'], $indent + 1);
                }
                if (!empty($node['truncated'])) {
                    $lines[] = "{$pad}  ...";
                }
                if ($type === 'map') {
                    return $lines === [] ? '(no variables)' : implode("\n", $lines);
                }

                return $head . " {\n" . implode("\n", $lines) . "\n{$pad}}";
            default:
                return $type;
        }
    }

    public static function json(mixed $value, bool $pretty = true): string
    {
        return json_encode($value, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE | ($pretty ? JSON_PRETTY_PRINT : 0)) . "\n";
    }

    private static function cell(mixed $value): string
    {
        if ($value === null) {
            return '';
        }
        if (is_bool($value)) {
            return $value ? 'true' : 'false';
        }
        if (is_int($value) || is_float($value) || is_string($value)) {
            return (string) $value;
        }

        return (string) json_encode($value, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE);
    }

    private static function width(string $text): int
    {
        $width = 0;
        foreach (explode("\n", $text) as $line) {
            $width = max($width, function_exists('mb_strlen') ? mb_strlen($line) : strlen($line));
        }

        return $width;
    }

    private static function pad(string $text, int $width): string
    {
        return $text . str_repeat(' ', max(0, $width - self::width($text)));
    }
}
