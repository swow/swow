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

use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Socket;
use Swow\Stream\EofStream;

use function fwrite;
use function str_contains;
use function str_starts_with;

use const STDERR;

/**
 * Optional TCP endpoint at an address the operator chooses.
 *
 * There is no authentication on it: whoever can connect gets the configured level.
 * Loopback (127.0.0.1 / ::1) keeps it local to the host or Pod; any other address
 * prints a notice at startup. In a Pod, loopback is still reachable from every container
 * of the Pod, which is why the production recommendation is the Unix socket only.
 *
 * With several workers one port can not be shared: pass port 0 for a random port,
 * or let restartAfterFork() add the worker id to the base port. The actual port is
 * published in the unit metadata.
 *
 * Without a Unix socket (Windows), the default configuration uses this transport on
 * 127.0.0.1 with a port the system picks, and the agent writes the unit record with
 * that address into the endpoint directory, so `sdb` finds it like a Unix socket.
 */
class TcpTransport extends SocketTransport
{
    protected int $boundPort = 0;

    protected int $basePort;

    /** @param string|null $dir endpoint directory for the unit record, written when there is no Unix socket */
    public function __construct(protected string $host = '127.0.0.1', protected int $port = 33284, ?string $dir = null)
    {
        $this->basePort = $port;
        $this->dir = $dir;
    }

    protected function getTransportName(): string
    {
        return 'tcp';
    }

    public static function isLoopback(string $host): bool
    {
        return $host === 'localhost' || $host === '::1' || str_starts_with($host, '127.');
    }

    protected function listen(DebuggerAgent $agent): EofStream
    {
        $type = str_contains($this->host, ':') ? Socket::TYPE_TCP6 : Socket::TYPE_TCP;
        $server = new EofStream("\n", $type);
        $server->bind($this->host, $this->port)->listen();
        $this->boundPort = $server->getSockPort();
        if (!static::isLoopback($this->host)) {
            fwrite(STDERR, "SDB notice: TCP endpoint {$this->host}:{$this->boundPort} is not a loopback address and has no authentication\n");
        }

        return $server;
    }

    public function restartAfterFork(DebuggerAgent $agent): void
    {
        $workerId = $agent->getConfig()->workerId;
        if ($this->basePort !== 0 && $workerId !== null) {
            $this->port = $this->basePort + $workerId;
        }
        parent::restartAfterFork($agent);
    }

    public function describe(): array
    {
        $host = str_contains($this->host, ':') ? "[{$this->host}]" : $this->host;

        return ['type' => 'tcp', 'address' => $host . ':' . ($this->boundPort ?: $this->port)];
    }
}
