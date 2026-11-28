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

namespace Swow\Tests\Debug\Debugger;

use PHPUnit\Framework\Attributes\CoversClass;
use PHPUnit\Framework\TestCase;
use Swow\Coroutine;
use Swow\Debug\Debugger\Client\ClientConnectionInterface;
use Swow\Debug\Debugger\Client\Renderer;
use Swow\Debug\Debugger\Client\Repl;
use Swow\Debug\Debugger\Client\ReplIoInterface;
use Swow\Debug\Debugger\DebuggerAgent;
use Swow\Debug\Debugger\DebuggerAgentConfig;
use Swow\Debug\Debugger\Transport\InProcessClientConnection;

use function file_put_contents;
use function json_encode;
use function sys_get_temp_dir;
use function tempnam;
use function unlink;

/**
 * The old SDB commands, now spoken through the protocol (in-process, as startWithTty() does).
 *
 * @internal
 */
#[CoversClass(Repl::class)]
#[CoversClass(Renderer::class)]
#[CoversClass(InProcessClientConnection::class)]
final class ReplTest extends TestCase
{
    private BufferReplIo $io;

    private Repl $repl;

    protected function setUp(): void
    {
        $agent = DebuggerAgent::start(new DebuggerAgentConfig(transports: [], audit: false));
        $this->assertNotNull($agent);
        $this->io = new BufferReplIo();
        $this->repl = new Repl(new InProcessClientConnection($agent), $this->io, inProcess: true);
    }

    protected function tearDown(): void
    {
        DebuggerAgent::stop();
    }

    public function testPrintWithoutSelectedCoroutineEvaluatesInANewOne(): void
    {
        $this->repl->execute('p 21 * 2');
        $this->assertSame("int(42)\n", $this->io->take());
        $this->repl->execute('');
        $this->assertSame("int(42)\n", $this->io->take(), 'an empty line repeats the last command');
    }

    public function testInspectingASuspendedCoroutine(): void
    {
        $coroutine = Coroutine::run(static function (): void {
            $marker = 'swow-local';
            Coroutine::yield();
        });
        try {
            $this->repl->execute('ps');
            $this->assertStringContainsString((string) $coroutine->getId(), $this->io->take());
            $this->repl->execute("co {$coroutine->getId()}");
            $output = $this->io->take();
            $this->assertStringContainsString('Swow\Coroutine::yield', $output);
            $this->assertStringContainsString('Coroutine::yield();', $output, 'the source around the frame is shown');
            $this->repl->execute('f 1');
            $this->assertStringContainsString('> | 1', $this->io->take());
            $this->repl->execute('p $marker');
            $this->assertSame("string(10) \"swow-local\"\n", $this->io->take());
            $this->repl->execute('vars');
            $this->assertStringContainsString("\$marker => 'swow-local'", $this->io->take());
            $this->repl->execute('l 2');
            $this->assertNotSame('', $this->io->take());
            $this->repl->execute("kill {$coroutine->getId()} -1");
            $output = $this->io->take();
            $this->assertStringContainsString("Coroutine#{$coroutine->getId()} killed", $output);
            $this->assertFalse($coroutine->isExecuting());
            $this->repl->execute('kill 999999999');
            $this->assertStringContainsString('not exists', $this->io->take());
        } finally {
            if ($coroutine->isExecuting()) {
                $coroutine->kill();
            }
        }
    }

    public function testExecRunsInAnIndependentCoroutine(): void
    {
        $this->repl->execute('exec Swow\Coroutine::getCurrent()->getId()');
        $output = $this->io->take();
        $this->assertMatchesRegularExpression('/^int\([0-9]+\)\n$/', $output);
        $this->assertNotSame('int(' . Coroutine::getCurrent()->getId() . ")\n", $output);
    }

    public function testHelpErrorsAndQuit(): void
    {
        $this->repl->execute('h');
        $help = $this->io->take();
        $this->assertStringContainsString('backtrace', $help);
        $this->assertStringContainsString('bt', $help);
        $this->assertStringContainsString('continue', $help);
        $this->repl->execute('frobnicate');
        $this->assertStringContainsString("Unknown command 'frobnicate'", $this->io->take());
        $this->repl->execute('bt');
        $this->assertStringContainsString('No coroutine selected', $this->io->take());
        $this->assertTrue($this->repl->execute('q'), 'the in-process console can not quit');
        $this->assertStringContainsString('shutdown', $this->io->take());
    }

    public function testBreakpointLocations(): void
    {
        $this->assertSame(['kind' => 'line', 'file' => 'Foo.php', 'line' => 12], Repl::parseLocation('Foo.php:12'));
        $this->assertSame(['kind' => 'function', 'function' => 'App\Foo::bar'], Repl::parseLocation('App\Foo::bar'));
        $this->assertSame(['kind' => 'exception', 'exceptionClass' => 'RuntimeException'], Repl::parseLocation('exception:RuntimeException'));
    }

    public function testRendererMapsSourcePathsAndRendersValues(): void
    {
        $map = tempnam(sys_get_temp_dir(), 'sdb_map');
        file_put_contents($map, json_encode(['/opt/www' => '/home/me/project']));
        try {
            $renderer = new Renderer($map);
            $this->assertSame('/home/me/project/app/Foo.php', $renderer->path('/opt/www/app/Foo.php'));
            $this->assertSame('<internal>', $renderer->path(null));
        } finally {
            unlink($map);
        }
        $renderer = new Renderer();
        $this->assertSame("+----+-------+\n| id | state |\n+----+-------+\n| 1  | ready |\n+----+-------+\n", $renderer->table([['id' => 1, 'state' => 'ready']]));
        $this->assertSame("(none)\n", $renderer->table([]));
        $this->assertSame("array(1) {\n  a => 1\n}\n", $renderer->value(['type' => 'array', 'count' => 1, 'children' => [['name' => 'a', 'value' => ['type' => 'int', 'value' => 1]]]]));
    }
}

/** @internal */
final class BufferReplIo implements ReplIoInterface
{
    private string $output = '';

    public function readLine(string $prompt, ClientConnectionInterface $connection, callable $onEvents): ?string
    {
        return null;
    }

    public function write(string $text): void
    {
        $this->output .= $text;
    }

    public function isTty(): bool
    {
        return false;
    }

    public function take(): string
    {
        $output = $this->output;
        $this->output = '';

        return $output;
    }
}
