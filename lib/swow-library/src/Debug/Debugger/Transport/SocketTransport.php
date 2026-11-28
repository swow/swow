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

use Swow\Coroutine;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\SocketException;
use Swow\Stream\EofStream;
use Throwable;

use function sleep;

/**
 * Accept loop shared by the Unix socket and TCP transports.
 *
 * Each accepted connection is served by an AgentConnection; all coroutines
 * created here are registered as agent coroutines so they are hidden from
 * listings and can not be killed through the protocol.
 */
abstract class SocketTransport implements TransportInterface
{
    protected ?EofStream $server = null;

    protected ?Coroutine $acceptCoroutine = null;

    abstract protected function listen(DebuggerAgent $agent): EofStream;

    abstract protected function getTransportName(): string;

    public function start(DebuggerAgent $agent): void
    {
        $server = $this->listen($agent);
        $server->setMaxMessageLength($agent->getConfig()->maxMessageBytes);
        $this->server = $server;
        $transportName = $this->getTransportName();
        $this->acceptCoroutine = $agent->runCoroutine(static function () use ($agent, $server, $transportName): void {
            $errorCount = 0;
            while (true) {
                try {
                    $connection = $server->accept();
                } catch (SocketException $exception) {
                    if (!$server->isAvailable()) {
                        return;
                    }
                    // a burst of accept errors (e.g. EMFILE) should not spin, give up after many in a row
                    if (++$errorCount > 10) {
                        $agent->getAudit()->log('transport.error', ['transport' => $transportName, 'error' => $exception->getMessage()]);

                        return;
                    }
                    sleep(1);
                    continue;
                }
                $errorCount = 0;
                $agent->runCoroutine(static function () use ($agent, $connection, $transportName): void {
                    (new AgentConnection($agent, $connection, $transportName))->serve();
                });
            }
        });
    }

    public function stop(): void
    {
        $server = $this->server;
        $this->server = null;
        $acceptCoroutine = $this->acceptCoroutine;
        $this->acceptCoroutine = null;
        if ($acceptCoroutine !== null && $acceptCoroutine->isExecuting() && $acceptCoroutine !== Coroutine::getCurrent()) {
            try {
                $acceptCoroutine->kill();
            } catch (Throwable) {
            }
        }
        if ($server !== null) {
            try {
                $server->close();
            } catch (Throwable) {
            }
        }
        $this->cleanup();
    }

    public function restartAfterFork(DebuggerAgent $agent): void
    {
        // the inherited descriptor still belongs to the parent's endpoint: close it without unlinking anything
        $server = $this->server;
        $this->server = null;
        $this->acceptCoroutine = null;
        if ($server !== null) {
            try {
                $server->close();
            } catch (Throwable) {
            }
        }
        $this->start($agent);
    }

    /** Remove files the endpoint owns */
    protected function cleanup(): void
    {
    }
}
