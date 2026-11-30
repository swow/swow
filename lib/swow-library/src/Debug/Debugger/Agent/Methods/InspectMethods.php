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

namespace Swow\Debug\Debugger\Agent\Methods;

use Swow\Coroutine;
use Swow\Debug\Debugger\Agent\MethodRegistry;
use Swow\Debug\Debugger\Agent\Session;
use Swow\Debug\Debugger\Agent\ValueRenderer;
use Swow\Debug\Debugger\DebuggerException;
use Swow\Debug\Debugger\DebuggerLevel;
use Throwable;

/**
 * Inspect-level methods: they return business values (arguments, variables), still without running user code.
 *
 * Reading variables evaluates get_defined_vars() in the frame, which attaches a symbol table to it;
 * that is the only change to the target, and the reason this is not the observe level.
 */
final class InspectMethods extends AbstractMethods
{
    public function register(MethodRegistry $registry): void
    {
        $registry
            ->register('coroutine.frames', DebuggerLevel::INSPECT, [$this, 'coroutineFrames'])
            ->register('frame.variables', DebuggerLevel::INSPECT, [$this, 'frameVariables']);
    }

    /**
     * @param array<string, mixed> $params id, frames.limit, render
     * @return array<string, mixed>
     */
    public function coroutineFrames(Session $session, array $params): array
    {
        $inspector = $this->agent->getInspector();
        $coroutine = $inspector->get(self::int($params, 'id'));
        $limit = self::int(self::array($params, 'frames'), 'limit', 50, 1, 1000);
        $renderer = $this->agent->getRenderer();
        $options = $renderer->normalizeOptions(self::structuredOnly($session, self::array($params, 'render')));

        return [
            'id' => $coroutine->getId(),
            'frames' => $inspector->frames($coroutine, $limit, static fn(mixed $value): array => $renderer->render($value, $options)),
        ];
    }

    /**
     * Variables of one frame; "path" walks into arrays/objects to page through big values.
     *
     * @param array<string, mixed> $params coroutineId, frame, path, render
     * @return array<string, mixed>
     */
    public function frameVariables(Session $session, array $params): array
    {
        $inspector = $this->agent->getInspector();
        $coroutine = $inspector->get(self::int($params, 'coroutineId'));
        if ($coroutine === Coroutine::getCurrent()) {
            throw new DebuggerException('Can not read the variables of the debugger itself', DebuggerException::INVALID_PARAMS);
        }
        $frame = self::int($params, 'frame', 0, 0);
        $path = self::array($params, 'path');
        $render = self::structuredOnly($session, self::array($params, 'render'));
        try {
            $variables = $coroutine->getDefinedVars($frame);
            if ($variables === []) {
                // Coroutine::getDefinedVars() still returns nothing for the entry frame of a coroutine
                // (the closure passed to Coroutine::run()), while get_defined_vars() evaluated there does;
                // eval() of another coroutine forbids switching, and this fixed expression runs no user code
                $variables = (array) $coroutine->eval('get_defined_vars()', $frame);
            }
        } catch (Throwable $throwable) {
            throw new DebuggerException("Unable to read frame #{$frame}: {$throwable->getMessage()}", DebuggerException::INVALID_PARAMS);
        }
        $renderer = $this->agent->getRenderer();
        if ($path === []) {
            $value = $renderer->renderMap($variables, $render);
        } else {
            $value = $renderer->render(ValueRenderer::descend($variables, $path), $render);
        }

        return ['coroutineId' => $coroutine->getId(), 'frame' => $frame, 'path' => $path, 'value' => $value];
    }

    /**
     * var_dump rendering runs __debugInfo(), i.e. user code, so it needs control.
     *
     * @param array<string, mixed> $render
     * @return array<string, mixed>
     */
    protected static function structuredOnly(Session $session, array $render): array
    {
        if (($render['style'] ?? ValueRenderer::STYLE_STRUCTURED) === ValueRenderer::STYLE_VAR_DUMP && !DebuggerLevel::allows($session->getLevel(), DebuggerLevel::CONTROL)) {
            throw new DebuggerException('render.style var_dump runs __debugInfo() and requires level control', DebuggerException::LEVEL_REQUIRED, ['required' => DebuggerLevel::CONTROL, 'current' => $session->getLevel(), 'ceiling' => $session->ceiling]);
        }

        return $render;
    }
}
