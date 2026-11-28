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

use Swow\Debug\Debugger\Client\ClientConnectionInterface;
use Swow\Debug\Debugger\Client\ReplIoInterface;
use Swow\Errno;
use Swow\Socket;
use Swow\SocketException;
use Swow\Stream\EofStream;

use function extension_loaded;
use function fwrite;
use function posix_isatty;

use const STDERR;
use const STDIN;
use const STDOUT;

/**
 * The terminal of the debugged process itself, read through Swow sockets so that waiting for
 * input suspends only the REPL coroutine (a plain fgets(STDIN) would block the whole process).
 */
final class SwowTtyReplIo implements ReplIoInterface
{
    private EofStream $input;

    /** null when STDOUT is not a terminal or pipe (e.g. redirected to a file), then fwrite() is used */
    private ?Socket $output;

    private bool $isTty = true;

    public function __construct()
    {
        if (extension_loaded('posix')) {
            $this->isTty = posix_isatty(STDIN) && posix_isatty(STDOUT) && posix_isatty(STDERR);
        }
        $this->input = new EofStream("\n", Socket::TYPE_STDIN);
        try {
            $this->output = new Socket(Socket::TYPE_STDOUT);
        } catch (SocketException) {
            $this->output = null;
        }
    }

    public function readLine(string $prompt, ClientConnectionInterface $connection, callable $onEvents): ?string
    {
        $this->write($prompt);
        while (true) {
            try {
                // wake up regularly to show events (breakpoint hits) while nobody types
                return $this->input->recvMessageString(200);
            } catch (SocketException $exception) {
                if ($exception->getCode() !== Errno::ETIMEDOUT) {
                    return null;
                }
            }
            $events = $connection->takeEvents();
            if ($events !== []) {
                $this->write("\n");
                $onEvents($events);
                $this->write($prompt);
            }
        }
    }

    public function write(string $text): void
    {
        if ($this->output !== null) {
            $this->output->send($text);
        } else {
            fwrite(STDOUT, $text);
        }
    }

    public function isTty(): bool
    {
        return $this->isTty;
    }
}
