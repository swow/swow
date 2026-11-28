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

use Swow\Debug\Debugger\DebuggerLevel;

/**
 * Protocol method name => the level it needs and its handler.
 *
 * The level here is the minimum; a handler may ask for more depending on its
 * parameters (e.g. a log point is inspect, a conditional breakpoint is control).
 * Methods at inspect or above are written to the audit log.
 */
final class MethodRegistry
{
    /** @var array<string, array{level: string|null, handler: callable(Session, array<string, mixed>): mixed}> */
    private array $methods = [];

    /** @param callable(Session $session, array<string, mixed> $params): mixed $handler */
    public function register(string $method, ?string $level, callable $handler): static
    {
        if ($level !== null) {
            DebuggerLevel::assertValid($level);
        }
        $this->methods[$method] = ['level' => $level, 'handler' => $handler];

        return $this;
    }

    /** @return array{level: string|null, handler: callable(Session, array<string, mixed>): mixed}|null */
    public function get(string $method): ?array
    {
        return $this->methods[$method] ?? null;
    }

    /** @return array<string, string|null> method => level, as reported by initialize */
    public function getLevels(): array
    {
        $levels = [];
        foreach ($this->methods as $name => $method) {
            $levels[$name] = $method['level'];
        }

        return $levels;
    }
}
