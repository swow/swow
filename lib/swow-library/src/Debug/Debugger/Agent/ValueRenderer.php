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

use Closure;
use Swow\Debug\Debugger\DebuggerException;
use UnitEnum;

use function array_key_exists;
use function count;
use function explode;
use function get_mangled_object_vars;
use function get_resource_type;
use function gettype;
use function interface_exists;
use function is_array;
use function is_bool;
use function is_float;
use function is_int;
use function is_object;
use function is_resource;
use function is_string;
use function max;
use function min;
use function preg_match;
use function spl_object_id;
use function str_starts_with;
use function strlen;
use function substr;
use function Swow\Debug\var_dump_return;

/**
 * Turns PHP values into JSON-safe trees with size limits.
 *
 * | style      | user code runs?                     | used for                               |
 * | structured | never (no __debugInfo/__toString)   | everything by default, safe in prod    |
 * | var_dump   | yes, var_dump calls __debugInfo     | the human REPL `print`, control only   |
 *
 * Structured objects are read with get_mangled_object_vars(), which bypasses magic methods.
 * Keys and property names matching the redaction patterns are replaced by "[redacted]";
 * this is a safety net, the inspect level still exposes business data.
 */
final class ValueRenderer
{
    public const STYLE_STRUCTURED = 'structured';
    public const STYLE_VAR_DUMP = 'var_dump';

    public const DEFAULT_REDACT_PATTERN = '/pass(word|wd)?|secret|token|authori[sz]ation|cookie|api[_-]?key|private[_-]?key|credential/i';

    private const MAX_VAR_DUMP_BYTES = 1024 * 1024;

    /** @param string[] $extraRedactPatterns */
    public function __construct(private bool $redactByDefault = true, private array $extraRedactPatterns = [])
    {
    }

    /**
     * @param array<string, mixed> $options maxDepth, maxChildren, maxString, redact, style
     * @return array{maxDepth: int, maxChildren: int, maxString: int, redact: bool, style: string}
     */
    public function normalizeOptions(array $options): array
    {
        $style = $options['style'] ?? self::STYLE_STRUCTURED;
        if ($style !== self::STYLE_STRUCTURED && $style !== self::STYLE_VAR_DUMP) {
            throw new DebuggerException("Unknown render style '{$style}'", DebuggerException::INVALID_PARAMS);
        }

        return [
            'maxDepth' => max(0, min(16, (int) ($options['maxDepth'] ?? 2))),
            'maxChildren' => max(1, min(10000, (int) ($options['maxChildren'] ?? 50))),
            'maxString' => max(16, min(1024 * 1024, (int) ($options['maxString'] ?? 256))),
            'redact' => (bool) ($options['redact'] ?? $this->redactByDefault),
            'style' => $style,
        ];
    }

    /**
     * @param array<string, mixed> $options
     * @return array<string, mixed>
     */
    public function render(mixed $value, array $options = []): array
    {
        $options = $this->normalizeOptions($options);
        if ($options['style'] === self::STYLE_VAR_DUMP) {
            $text = var_dump_return($value);
            $truncated = strlen($text) > self::MAX_VAR_DUMP_BYTES;

            return ['type' => 'text', 'value' => $truncated ? substr($text, 0, self::MAX_VAR_DUMP_BYTES) : $text, 'truncated' => $truncated];
        }

        return $this->renderValue($value, $options, 0, []);
    }

    /**
     * Render a name => value map (e.g. the variables of a frame) as children.
     *
     * @param array<array-key, mixed> $values
     * @param array<string, mixed> $options
     * @return array<string, mixed>
     */
    public function renderMap(array $values, array $options = []): array
    {
        $options = $this->normalizeOptions($options);
        $children = [];
        $count = 0;
        foreach ($values as $name => $value) {
            if (++$count > $options['maxChildren']) {
                break;
            }
            $children[] = ['name' => (string) $name, 'value' => $this->renderChild((string) $name, $value, $options, 0, [])];
        }

        return ['type' => 'map', 'count' => count($values), 'children' => $children, 'truncated' => count($values) > $options['maxChildren']];
    }

    public function isRedactedName(string $name): bool
    {
        if (preg_match(self::DEFAULT_REDACT_PATTERN, $name)) {
            return true;
        }
        foreach ($this->extraRedactPatterns as $pattern) {
            if (preg_match($pattern, $name)) {
                return true;
            }
        }

        return false;
    }

    /**
     * Walk into a value by a path of array keys / property names without running user code.
     *
     * @param array<int, string|int> $path
     */
    public static function descend(mixed $value, array $path): mixed
    {
        foreach ($path as $index => $key) {
            if (is_array($value)) {
                if (!array_key_exists($key, $value)) {
                    throw new DebuggerException("Path element #{$index} '{$key}' not found", DebuggerException::INVALID_PARAMS);
                }
                $value = $value[$key];
            } elseif (is_object($value) && !$value instanceof Closure) {
                $found = false;
                foreach (get_mangled_object_vars($value) as $mangled => $property) {
                    if (self::demangle((string) $mangled)[0] === (string) $key) {
                        $value = $property;
                        $found = true;
                        break;
                    }
                }
                if (!$found) {
                    throw new DebuggerException("Path element #{$index} '{$key}' not found", DebuggerException::INVALID_PARAMS);
                }
            } else {
                throw new DebuggerException("Path element #{$index} '{$key}' is not inside an array or an object", DebuggerException::INVALID_PARAMS);
            }
        }

        return $value;
    }

    /**
     * @param array{maxDepth: int, maxChildren: int, maxString: int, redact: bool, style: string} $options
     * @param array<int, true> $seen object ids on the current path, to stop at recursion
     * @return array<string, mixed>
     */
    private function renderChild(string $name, mixed $value, array $options, int $depth, array $seen): array
    {
        if ($options['redact'] && $this->isRedactedName($name)) {
            return ['type' => gettype($value) === 'object' ? 'object' : gettype($value), 'value' => '[redacted]', 'redacted' => true];
        }

        return $this->renderValue($value, $options, $depth, $seen);
    }

    /**
     * @param array{maxDepth: int, maxChildren: int, maxString: int, redact: bool, style: string} $options
     * @param array<int, true> $seen
     * @return array<string, mixed>
     */
    private function renderValue(mixed $value, array $options, int $depth, array $seen): array
    {
        if ($value === null) {
            return ['type' => 'null'];
        }
        if (is_bool($value)) {
            return ['type' => 'bool', 'value' => $value];
        }
        if (is_int($value)) {
            return ['type' => 'int', 'value' => $value];
        }
        if (is_float($value)) {
            return ['type' => 'float', 'value' => $value];
        }
        if (is_string($value)) {
            $length = strlen($value);
            $node = ['type' => 'string', 'value' => $length > $options['maxString'] ? substr($value, 0, $options['maxString']) : $value, 'length' => $length];
            if ($length > $options['maxString']) {
                $node['truncated'] = true;
            }

            return $node;
        }
        if (is_array($value)) {
            $node = ['type' => 'array', 'count' => count($value)];
            if ($depth >= $options['maxDepth']) {
                $node['truncated'] = $value !== [];

                return $node;
            }
            $children = [];
            $index = 0;
            foreach ($value as $key => $item) {
                if (++$index > $options['maxChildren']) {
                    break;
                }
                $children[] = ['name' => (string) $key, 'value' => $this->renderChild((string) $key, $item, $options, $depth + 1, $seen)];
            }
            $node['children'] = $children;
            if (count($value) > $options['maxChildren']) {
                $node['truncated'] = true;
            }

            return $node;
        }
        if (is_object($value)) {
            $id = spl_object_id($value);
            $node = ['type' => 'object', 'class' => $value::class, 'id' => $id];
            if (interface_exists(UnitEnum::class) && $value instanceof UnitEnum) {
                $node['case'] = $value->name;

                return $node;
            }
            if ($value instanceof Closure) {
                return $node;
            }
            if (isset($seen[$id])) {
                $node['recursion'] = true;

                return $node;
            }
            $properties = get_mangled_object_vars($value);
            $node['count'] = count($properties);
            if ($depth >= $options['maxDepth']) {
                $node['truncated'] = $properties !== [];

                return $node;
            }
            $seen[$id] = true;
            $children = [];
            $index = 0;
            foreach ($properties as $mangled => $item) {
                if (++$index > $options['maxChildren']) {
                    break;
                }
                [$name, $visibility] = self::demangle((string) $mangled);
                $children[] = ['name' => $name, 'visibility' => $visibility, 'value' => $this->renderChild($name, $item, $options, $depth + 1, $seen)];
            }
            $node['children'] = $children;
            if (count($properties) > $options['maxChildren']) {
                $node['truncated'] = true;
            }

            return $node;
        }
        if (is_resource($value)) {
            return ['type' => 'resource', 'resourceType' => get_resource_type($value)];
        }

        return ['type' => gettype($value)];
    }

    /**
     * "\0*\0name" => [name, protected], "\0Class\0name" => [name, private], "name" => [name, public]
     *
     * @return array{0: string, 1: string}
     */
    private static function demangle(string $mangled): array
    {
        if (!str_starts_with($mangled, "\0")) {
            return [$mangled, 'public'];
        }
        $parts = explode("\0", $mangled, 3);
        $name = $parts[2] ?? $mangled;

        return [$name, ($parts[1] ?? '') === '*' ? 'protected' : 'private'];
    }
}
