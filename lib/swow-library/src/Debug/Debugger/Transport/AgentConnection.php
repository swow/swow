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

use Swow\Channel;
use Swow\ChannelException;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerException;
use Swow\SocketException;
use Swow\Stream\EofStream;
use Swow\Stream\MessageTooLargeException;
use Throwable;

use function usleep;

/**
 * One client connection of a socket transport.
 *
 * | coroutine | does                                                                    |
 * | reader    | reads one request per line, handles it, queues the response             |
 * | writer    | sends queued lines in order, then runs the hooks of that response       |
 *
 * Responses wait for room in the queue; events are dropped when the queue is full,
 * and the next delivered event carries the number of dropped ones, so a slow client
 * can neither block the agent nor grow its memory.
 */
final class AgentConnection
{
    private Channel $outbox;

    public function __construct(
        private DebuggerAgent $agent,
        private EofStream $socket,
        private string $transport,
    ) {
        $this->outbox = new Channel($agent->getConfig()->maxEventQueue);
    }

    public function serve(): void
    {
        $agent = $this->agent;
        $socket = $this->socket;
        $outbox = $this->outbox;
        try {
            $session = $agent->openSession($this->transport, static function (string $line, bool $droppable) use ($outbox): bool {
                try {
                    $outbox->push([$line, []], $droppable ? 0 : -1);

                    return true;
                } catch (ChannelException) {
                    return false;
                }
            });
        } catch (DebuggerException $exception) {
            try {
                $socket->sendMessage(DebuggerAgent::encode(['jsonrpc' => '2.0', 'id' => null, 'error' => $exception->toRpcError()]));
            } catch (Throwable) {
            }
            $socket->close();

            return;
        }
        $writer = $agent->runCoroutine(static function () use ($socket, $outbox): void {
            while (true) {
                try {
                    [$line, $hooks] = $outbox->pop();
                } catch (ChannelException) {
                    return;
                }
                try {
                    $socket->sendMessage($line);
                } catch (SocketException) {
                    return;
                } finally {
                    foreach ($hooks as $hook) {
                        $hook();
                    }
                }
            }
        });
        try {
            while (true) {
                try {
                    $line = $socket->recvMessageString();
                } catch (MessageTooLargeException $exception) {
                    $error = new DebuggerException($exception->getMessage(), DebuggerException::LIMIT_EXCEEDED, ['limit' => 'maxMessageBytes']);
                    $outbox->push([DebuggerAgent::encode(['jsonrpc' => '2.0', 'id' => null, 'error' => $error->toRpcError()]), []]);
                    break;
                }
                $response = $agent->handleLine($session, $line);
                $hooks = $session->takeAfterResponse();
                if ($response !== null) {
                    $outbox->push([$response, $hooks]);
                } else {
                    foreach ($hooks as $hook) {
                        $hook();
                    }
                }
            }
        } catch (SocketException|ChannelException) {
            // the client went away
        } finally {
            $agent->closeSession($session);
            // give the writer up to a second to flush what is queued (e.g. a final error), then stop it
            for ($wait = 0; $wait < 100 && $outbox->getLength() > 0 && $writer->isExecuting() && $socket->isAvailable(); $wait++) {
                usleep(10 * 1000);
            }
            $outbox->close();
            if ($writer->isExecuting()) {
                try {
                    $writer->kill();
                } catch (Throwable) {
                }
            }
            try {
                $socket->close();
            } catch (Throwable) {
            }
        }
    }
}
