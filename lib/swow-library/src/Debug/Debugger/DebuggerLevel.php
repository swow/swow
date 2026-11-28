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

use function implode;
use function in_array;

/**
 * Capability levels of the debugger agent.
 *
 * Each level includes the ones below it:
 *
 * | level   | allows                                                                       |
 * | observe | coroutine list, stacks without argument values, waits, resources, snapshot  |
 * | inspect | argument values, frame variables, log points that only read variables       |
 * | control | pause/step/breakpoints, evaluate, execute, kill, killAll, shutdown            |
 *
 * Levels are a switch the person who starts the agent sets, not access control:
 * anyone who can reach an endpoint gets what the configured ceiling allows.
 */
final class DebuggerLevel
{
    public const OBSERVE = 'observe';
    public const INSPECT = 'inspect';
    public const CONTROL = 'control';

    public const ALL = [self::OBSERVE, self::INSPECT, self::CONTROL];

    public static function isValid(string $level): bool
    {
        return in_array($level, self::ALL, true);
    }

    public static function assertValid(string $level): string
    {
        if (!self::isValid($level)) {
            throw new DebuggerException(
                "Unknown level '{$level}', expected one of " . implode(', ', self::ALL),
                DebuggerException::INVALID_PARAMS
            );
        }

        return $level;
    }

    public static function rank(string $level): int
    {
        return match ($level) {
            self::OBSERVE => 1,
            self::INSPECT => 2,
            self::CONTROL => 3,
            default => 0,
        };
    }

    /** Whether $granted covers $required */
    public static function allows(string $granted, string $required): bool
    {
        return self::rank($granted) >= self::rank($required);
    }

    public static function min(string $a, string $b): string
    {
        return self::rank($a) <= self::rank($b) ? $a : $b;
    }
}
