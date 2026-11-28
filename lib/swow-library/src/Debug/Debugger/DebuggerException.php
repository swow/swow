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

use Swow\Exception;
use Throwable;

/**
 * A protocol error with a stable string code.
 *
 * Clients (and AI agents) branch on the error code, never on the message.
 * The numeric JSON-RPC code is derived from it.
 */
class DebuggerException extends Exception
{
    public const PARSE_ERROR = 'ParseError';
    public const INVALID_REQUEST = 'InvalidRequest';
    public const METHOD_NOT_FOUND = 'MethodNotFound';
    public const INVALID_PARAMS = 'InvalidParams';
    public const INTERNAL_ERROR = 'InternalError';
    public const LEVEL_REQUIRED = 'LevelRequired';
    public const LEVEL_CEILING = 'LevelCeiling';
    public const NOT_INITIALIZED = 'NotInitialized';
    public const PROTOCOL_VERSION_MISMATCH = 'ProtocolVersionMismatch';
    public const COROUTINE_NOT_FOUND = 'CoroutineNotFound';
    public const CONTROLLED_BY_OTHER_SESSION = 'ControlledByOtherSession';
    public const NOT_PAUSED = 'NotPaused';
    public const LIMIT_EXCEEDED = 'LimitExceeded';
    public const BUSY = 'Busy';
    public const ENGINE_UNAVAILABLE = 'EngineUnavailable';
    public const EVALUATION_FAILED = 'EvaluationFailed';
    public const TOO_MANY_SESSIONS = 'TooManySessions';

    public const RPC_CODES = [
        self::PARSE_ERROR => -32700,
        self::INVALID_REQUEST => -32600,
        self::METHOD_NOT_FOUND => -32601,
        self::INVALID_PARAMS => -32602,
        self::INTERNAL_ERROR => -32603,
        self::LEVEL_REQUIRED => -32001,
        self::LEVEL_CEILING => -32002,
        self::NOT_INITIALIZED => -32003,
        self::PROTOCOL_VERSION_MISMATCH => -32004,
        self::COROUTINE_NOT_FOUND => -32010,
        self::CONTROLLED_BY_OTHER_SESSION => -32011,
        self::NOT_PAUSED => -32012,
        self::LIMIT_EXCEEDED => -32020,
        self::BUSY => -32021,
        self::ENGINE_UNAVAILABLE => -32030,
        self::EVALUATION_FAILED => -32040,
        self::TOO_MANY_SESSIONS => -32050,
    ];

    /** @var array<string, mixed> */
    protected array $data;

    protected string $errorCode;

    /** @param array<string, mixed> $data extra fields sent in error.data */
    public function __construct(string $message, string $errorCode = self::INTERNAL_ERROR, array $data = [], ?Throwable $previous = null)
    {
        parent::__construct($message, 0, $previous);
        $this->errorCode = $errorCode;
        $this->data = $data;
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

    public function getRpcCode(): int
    {
        return static::RPC_CODES[$this->errorCode] ?? -32603;
    }

    /** @return array{code: int, message: string, data: array<string, mixed>} */
    public function toRpcError(): array
    {
        return [
            'code' => $this->getRpcCode(),
            'message' => $this->getMessage(),
            'data' => ['code' => $this->errorCode] + $this->data,
        ];
    }
}
