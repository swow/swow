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

use RuntimeException;

/**
 * An error response or a connection failure seen by the client.
 *
 * The client side never needs the Swow extension, so it does not reuse DebuggerException.
 */
class ClientException extends RuntimeException
{
    /** @param array<string, mixed> $data error.data of the response */
    public function __construct(string $message, protected string $errorCode = 'ClientError', protected array $data = [])
    {
        parent::__construct($message);
    }

    public function getErrorCode(): string
    {
        return $this->errorCode;
    }

    /** @return array<string, mixed> */
    public function getData(): array
    {
        return $this->data;
    }
}
