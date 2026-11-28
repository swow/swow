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

use function microtime;

/**
 * State of one client connection.
 *
 * Everything a session creates belongs to it and is released when it ends:
 * breakpoints are removed and paused coroutines are resumed, so a dropped
 * connection never leaves a request stuck.
 *
 * | requireElevation | level at start | after session.elevate (until the TTL)  |
 * | false            | ceiling        | (not needed)                           |
 * | true             | observe        | requested level, at most the ceiling   |
 */
final class Session
{
    public bool $initialized = false;

    /** @var array<string, mixed> what the client reported in initialize */
    public array $client = [];

    public ?string $reason = null;

    public ?float $elevationExpiresAt = null;

    /** @var array<string, true> */
    public array $subscriptions = [];

    /** @var array<string, int> */
    public array $methodCounts = [];

    /** @var array<int, float|null> coroutine id => lease expiry (null: until the session ends) */
    public array $pausedCoroutines = [];

    /** @var array<int, float|null> engine breakpoint id => expiry */
    public array $breakpoints = [];

    public int $droppedEvents = 0;

    public float $openedAt;

    private string $level;

    /** @var callable(string, bool): bool */
    private $sender;

    /** @var array<callable(): void> */
    private array $afterResponse = [];

    /** @param callable(string $line, bool $droppable): bool $sender returns false when a droppable line was dropped */
    public function __construct(
        public string $id,
        public string $transport,
        callable $sender,
        public string $ceiling,
        public bool $requireElevation,
    ) {
        $this->sender = $sender;
        $this->level = $requireElevation ? DebuggerLevel::OBSERVE : $ceiling;
        $this->openedAt = microtime(true);
    }

    public function getLevel(): string
    {
        if ($this->elevationExpiresAt !== null && microtime(true) >= $this->elevationExpiresAt) {
            $this->dropElevation();
        }

        return $this->level;
    }

    public function elevate(string $level, ?float $expiresAt): void
    {
        $this->level = $level;
        $this->elevationExpiresAt = $expiresAt;
    }

    public function dropElevation(): void
    {
        $this->level = $this->requireElevation ? DebuggerLevel::OBSERVE : $this->ceiling;
        $this->elevationExpiresAt = null;
    }

    public function send(string $line, bool $droppable = false): bool
    {
        return ($this->sender)($line, $droppable);
    }

    /** Run $hook after the response of the current request was written (e.g. exit after replying) */
    public function deferAfterResponse(callable $hook): void
    {
        $this->afterResponse[] = $hook;
    }

    /** @return array<callable(): void> */
    public function takeAfterResponse(): array
    {
        $hooks = $this->afterResponse;
        $this->afterResponse = [];

        return $hooks;
    }

    public function isSubscribed(string $topic): bool
    {
        return isset($this->subscriptions[$topic]) || isset($this->subscriptions['*']);
    }

    /** @return array<string, mixed> */
    public function describe(): array
    {
        return [
            'sessionId' => $this->id,
            'transport' => $this->transport,
            'client' => $this->client,
            'reason' => $this->reason,
        ];
    }
}
