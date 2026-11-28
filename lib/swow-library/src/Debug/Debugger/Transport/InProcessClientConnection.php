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

namespace Swow\Debug\Debugger\Transport;

use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\Client\ClientConnectionInterface;
use Swow\Debug\Debugger\Client\ClientException;
use Swow\Debug\Debugger\DebuggerAgent;

use function array_shift;
use function is_array;
use function json_decode;
use function microtime;
use function usleep;

/**
 * The REPL of DebuggerAgent::startWithTty() talking to the agent of its own process,
 * without a socket: requests go straight to DebuggerAgent::handleMessage() under a normal session,
 * so levels, auditing and release-on-close work exactly as for remote clients.
 */
final class InProcessClientConnection implements ClientConnectionInterface
{
    private Session $session;

    private int $nextId = 0;

    /** @var array<int, array<string, mixed>> */
    private array $events = [];

    public function __construct(private DebuggerAgent $agent, string $transport = 'in-process')
    {
        $events = &$this->events;
        $this->session = $agent->openSession($transport, static function (string $line) use (&$events): bool {
            $message = json_decode($line, true);
            if (is_array($message) && ($message['method'] ?? null) === 'event') {
                $events[] = $message['params'] ?? [];
            }

            return true;
        });
        $this->call('initialize', ['protocolVersion' => DebuggerAgent::PROTOCOL_VERSION, 'client' => ['name' => 'sdb-tty'], 'events' => ['*']]);
    }

    public function call(string $method, array $params = []): mixed
    {
        $response = $this->agent->handleMessage($this->session, ['jsonrpc' => '2.0', 'id' => ++$this->nextId, 'method' => $method, 'params' => $params]);
        foreach ($this->session->takeAfterResponse() as $hook) {
            $hook();
        }
        if (isset($response['error'])) {
            $data = $response['error']['data'] ?? [];

            throw new ClientException((string) $response['error']['message'], (string) ($data['code'] ?? 'Error'), $data);
        }

        return $response['result'] ?? null;
    }

    public function takeEvents(): array
    {
        $events = $this->events;
        $this->events = [];

        return $events;
    }

    public function waitEvent(float $timeout): ?array
    {
        $deadline = microtime(true) + $timeout;
        while ($this->events === []) {
            if (microtime(true) >= $deadline) {
                return null;
            }
            // a coroutine sleep: the rest of the process keeps running while the REPL waits
            usleep(10 * 1000);
        }

        return array_shift($this->events);
    }

    public function getStream(): mixed
    {
        return null;
    }

    public function close(): void
    {
        $this->agent->closeSession($this->session);
    }
}
