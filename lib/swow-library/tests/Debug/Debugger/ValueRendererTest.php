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

use LogicException;
use PHPUnit\Framework\Attributes\CoversClass;
use PHPUnit\Framework\TestCase;
use stdClass;
use Swow\Debug\Debugger\Agent\ValueRenderer;
use Swow\Debug\Debugger\DebuggerException;

use function str_repeat;

/** @internal */
#[CoversClass(ValueRenderer::class)]
final class ValueRendererTest extends TestCase
{
    public function testStructuredRenderingNeverRunsUserCode(): void
    {
        $renderer = new ValueRenderer();
        $node = $renderer->render(new TrapObject());
        $this->assertSame('object', $node['type']);
        $this->assertSame(TrapObject::class, $node['class']);
        $children = [];
        foreach ($node['children'] as $child) {
            $children[$child['name']] = $child;
        }
        $this->assertSame('public', $children['visible']['visibility']);
        $this->assertSame('protected', $children['inner']['visibility']);
        $this->assertSame('private', $children['secretive']['visibility']);
        $this->assertSame(1, $children['visible']['value']['value']);
    }

    public function testVarDumpStyleIsTheOldPrintOutput(): void
    {
        $this->assertSame(['type' => 'text', 'value' => "int(42)\n", 'truncated' => false], (new ValueRenderer())->render(42, ['style' => 'var_dump']));
    }

    public function testRedactionDepthAndTruncation(): void
    {
        $renderer = new ValueRenderer();
        $node = $renderer->render(['user' => ['name' => 'a', 'password' => 'p', 'api_key' => 'k'], 'blob' => str_repeat('x', 300)], ['maxDepth' => 2]);
        $user = $node['children'][0]['value'];
        $this->assertSame('[redacted]', $user['children'][1]['value']['value']);
        $this->assertTrue($user['children'][2]['value']['redacted']);
        $blob = $node['children'][1]['value'];
        $this->assertTrue($blob['truncated']);
        $this->assertSame(300, $blob['length']);
        $shallow = $renderer->render(['a' => ['b' => 1]], ['maxDepth' => 1]);
        $this->assertSame(['type' => 'array', 'count' => 1, 'truncated' => true], $shallow['children'][0]['value']);
        $plain = $renderer->render(['password' => 'p'], ['redact' => false]);
        $this->assertSame('p', $plain['children'][0]['value']['value']);
        $many = $renderer->render([1, 2, 3], ['maxChildren' => 2]);
        $this->assertCount(2, $many['children']);
        $this->assertTrue($many['truncated']);
    }

    public function testRecursionAndDescend(): void
    {
        $object = new stdClass();
        $object->self = $object;
        $object->list = ['deep' => 'value'];
        $node = (new ValueRenderer())->render($object, ['maxDepth' => 5]);
        $this->assertTrue($node['children'][0]['value']['recursion']);
        $this->assertSame('value', ValueRenderer::descend(['o' => $object], ['o', 'list', 'deep']));
        $this->expectException(DebuggerException::class);
        ValueRenderer::descend(['o' => $object], ['o', 'missing']);
    }
}

/** @internal */
abstract class TrapBase
{
    protected string $inner = 'i';

    public function inner(): string
    {
        return $this->inner;
    }
}

/** @internal */
final class TrapObject extends TrapBase
{
    public int $visible = 1;

    private string $secretive = 's';

    public function __debugInfo(): array
    {
        throw new LogicException('__debugInfo must not run');
    }

    public function __toString(): string
    {
        throw new LogicException('__toString must not run');
    }

    public function __get(string $name): mixed
    {
        throw new LogicException('__get must not run');
    }

    public function secretive(): string
    {
        return $this->secretive;
    }
}
