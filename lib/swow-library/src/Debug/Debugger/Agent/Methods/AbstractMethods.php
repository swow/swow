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

use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerException;

use function is_array;
use function is_bool;
use function is_int;
use function is_numeric;
use function is_string;
use function max;
use function min;

/** A group of protocol methods with parameter helpers that turn bad input into InvalidParams */
abstract class AbstractMethods
{
    public function __construct(protected DebuggerAgent $agent)
    {
    }

    abstract public function register(MethodRegistry $registry): void;

    /** @param array<string, mixed> $params */
    protected static function int(array $params, string $name, ?int $default = null, ?int $min = null, ?int $max = null): int
    {
        $value = $params[$name] ?? $default;
        if (is_string($value) && is_numeric($value)) {
            $value = (int) $value;
        }
        if (!is_int($value)) {
            throw new DebuggerException("Parameter '{$name}' must be an integer", DebuggerException::INVALID_PARAMS);
        }
        if ($min !== null) {
            $value = max($min, $value);
        }
        if ($max !== null) {
            $value = min($max, $value);
        }

        return $value;
    }

    /** @param array<string, mixed> $params */
    protected static function optionalInt(array $params, string $name): ?int
    {
        return ($params[$name] ?? null) === null ? null : static::int($params, $name);
    }

    /** @param array<string, mixed> $params */
    protected static function string(array $params, string $name, ?string $default = null): string
    {
        $value = $params[$name] ?? $default;
        if (!is_string($value) || $value === '') {
            throw new DebuggerException("Parameter '{$name}' must be a non-empty string", DebuggerException::INVALID_PARAMS);
        }

        return $value;
    }

    /** @param array<string, mixed> $params */
    protected static function optionalString(array $params, string $name): ?string
    {
        $value = $params[$name] ?? null;
        if ($value !== null && !is_string($value)) {
            throw new DebuggerException("Parameter '{$name}' must be a string", DebuggerException::INVALID_PARAMS);
        }

        return $value;
    }

    /** @param array<string, mixed> $params */
    protected static function bool(array $params, string $name, bool $default): bool
    {
        $value = $params[$name] ?? $default;
        if (!is_bool($value)) {
            throw new DebuggerException("Parameter '{$name}' must be a boolean", DebuggerException::INVALID_PARAMS);
        }

        return $value;
    }

    /**
     * @param array<string, mixed> $params
     * @param array<mixed> $default
     * @return array<mixed>
     */
    protected static function array(array $params, string $name, array $default = []): array
    {
        $value = $params[$name] ?? $default;
        if (!is_array($value)) {
            throw new DebuggerException("Parameter '{$name}' must be an array or an object", DebuggerException::INVALID_PARAMS);
        }

        return $value;
    }
}
