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

use function array_shift;
use function fclose;
use function fgets;
use function fwrite;
use function is_array;
use function is_resource;
use function json_decode;
use function json_encode;
use function max;
use function microtime;
use function str_ends_with;
use function stream_get_meta_data;
use function stream_set_timeout;
use function stream_socket_client;
use function strlen;
use function substr;

use const JSON_UNESCAPED_SLASHES;
use const JSON_UNESCAPED_UNICODE;
use const STREAM_CLIENT_CONNECT;

/**
 * JSON-RPC client over a Unix socket or TCP, using only PHP's standard stream functions
 * (no Swow extension needed, so `php -n vendor/bin/sdb` works in any container).
 */
final class StreamClientConnection implements ClientConnectionInterface
{
    public const PROTOCOL_VERSION = '1.0';

    /** @var resource */
    private $stream;

    private int $nextId = 0;

    private string $buffer = '';

    /** @var array<int, array<string, mixed>> */
    private array $events = [];

    /** @var array<string, mixed> */
    private array $initializeResult = [];

    /** @param string $address "unix:///path/to.sock" or "tcp://127.0.0.1:33284" */
    public function __construct(private string $address, private float $timeout = 30.0)
    {
        $stream = @stream_socket_client($address, $errno, $error, $timeout, STREAM_CLIENT_CONNECT);
        if (!is_resource($stream)) {
            throw new ClientException("Unable to connect to {$address}: {$error} ({$errno})", 'ConnectionFailed', ['errno' => $errno]);
        }
        $this->stream = $stream;
    }

    /**
     * @param array<string, mixed> $params client, reason, events
     * @return array<string, mixed>
     */
    public function initialize(array $params = []): array
    {
        $this->initializeResult = (array) $this->call('initialize', $params + ['protocolVersion' => self::PROTOCOL_VERSION]);

        return $this->initializeResult;
    }

    /** @return array<string, mixed> */
    public function getInitializeResult(): array
    {
        return $this->initializeResult;
    }

    public function getAddress(): string
    {
        return $this->address;
    }

    public function call(string $method, array $params = []): mixed
    {
        $id = ++$this->nextId;
        $this->send(['jsonrpc' => '2.0', 'id' => $id, 'method' => $method, 'params' => $params === [] ? (object) [] : $params]);
        $deadline = microtime(true) + $this->timeout;
        while (true) {
            $message = $this->receive(max(0.001, $deadline - microtime(true)));
            if ($message === null) {
                throw new ClientException("No response to {$method} within {$this->timeout} seconds", 'Timeout');
            }
            if (($message['method'] ?? null) === 'event') {
                $this->events[] = $message['params'] ?? [];
                continue;
            }
            if (($message['id'] ?? null) !== $id && ($message['id'] ?? null) !== null) {
                continue;
            }
            if (isset($message['error'])) {
                $error = $message['error'];
                $data = is_array($error['data'] ?? null) ? $error['data'] : [];

                throw new ClientException((string) ($error['message'] ?? 'Unknown error'), (string) ($data['code'] ?? 'Error'), $data);
            }

            return $message['result'] ?? null;
        }
    }

    public function takeEvents(): array
    {
        $events = $this->events;
        $this->events = [];

        return $events;
    }

    public function waitEvent(float $timeout): ?array
    {
        if ($this->events !== []) {
            return array_shift($this->events);
        }
        $deadline = microtime(true) + $timeout;
        while (($remaining = $deadline - microtime(true)) > 0) {
            $message = $this->receive($remaining);
            if ($message === null) {
                return null;
            }
            if (($message['method'] ?? null) === 'event') {
                return $message['params'] ?? [];
            }
        }

        return null;
    }

    /** Read whatever events are already waiting, without blocking long */
    public function pollEvents(): void
    {
        while (($message = $this->receive(0.001)) !== null) {
            if (($message['method'] ?? null) === 'event') {
                $this->events[] = $message['params'] ?? [];
            }
        }
    }

    public function getStream(): mixed
    {
        return $this->stream;
    }

    public function close(): void
    {
        if (is_resource($this->stream)) {
            fclose($this->stream);
        }
    }

    /** @param array<string, mixed> $message */
    private function send(array $message): void
    {
        $line = json_encode($message, JSON_UNESCAPED_SLASHES | JSON_UNESCAPED_UNICODE) . "\n";
        $written = 0;
        $length = strlen($line);
        while ($written < $length) {
            $result = @fwrite($this->stream, $written === 0 ? $line : (string) substr($line, $written));
            if ($result === false || $result === 0) {
                throw new ClientException("Connection to {$this->address} is closed", 'ConnectionClosed');
            }
            $written += $result;
        }
    }

    /**
     * Read one message; a line cut by the timeout is kept and completed by the next call.
     *
     * @return array<string, mixed>|null
     */
    private function receive(float $timeout): ?array
    {
        $deadline = microtime(true) + $timeout;
        while (true) {
            $remaining = max(0.001, $deadline - microtime(true));
            $seconds = (int) $remaining;
            stream_set_timeout($this->stream, $seconds, (int) (($remaining - $seconds) * 1000000));
            $chunk = fgets($this->stream);
            if ($chunk === false) {
                $meta = stream_get_meta_data($this->stream);
                if ($meta['timed_out']) {
                    return null;
                }

                throw new ClientException("Connection to {$this->address} is closed", 'ConnectionClosed');
            }
            $this->buffer .= $chunk;
            if (!str_ends_with($this->buffer, "\n")) {
                if (microtime(true) >= $deadline) {
                    return null;
                }
                continue;
            }
            $line = $this->buffer;
            $this->buffer = '';
            $message = json_decode($line, true);
            if (is_array($message)) {
                return $message;
            }
        }
    }
}
