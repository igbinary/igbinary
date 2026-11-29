--TEST--
An object with a pending __wakeup() or __unserialize() call survives an earlier call that drops the last reference to it
--SKIPIF--
<?php if (PHP_VERSION_ID < 70400) die('skip __unserialize requires PHP 7.4'); ?>
--FILE--
<?php
// $holder->first is unserialized before $holder->second, so its __wakeup() runs first.
// It removes the only reference the unserialized data holds to $holder->second,
// while the call to __wakeup() or __unserialize() of that object is still pending.
class Holder {
    public $first;
    public $second;
}

class DropsSibling {
    public static $throw = false;
    public $holder;

    public function __wakeup() {
        trace('DropsSibling::__wakeup');
        $this->holder->second = null;
        if (self::$throw) {
            throw new Exception('thrown by DropsSibling::__wakeup');
        }
    }
}

class WakeupTarget {
    public $value = 'intact';

    public function __wakeup() {
        trace('WakeupTarget::__wakeup value=' . $this->value);
    }

    public function __destruct() {
        trace('WakeupTarget::__destruct');
    }
}

class UnserializeTarget {
    public $value = 'intact';

    public function __serialize(): array {
        return ['value' => $this->value];
    }

    public function __unserialize(array $data): void {
        trace('UnserializeTarget::__unserialize value=' . $data['value']);
        $this->value = $data['value'];
    }

    public function __destruct() {
        trace('UnserializeTarget::__destruct');
    }
}

// Only trace while unserializing: the objects built here are destructed whenever the cycle collector runs.
$tracing = false;
function trace($line) {
    if ($GLOBALS['tracing']) {
        echo $line, "\n";
    }
}

function build($target) {
    $holder = new Holder();
    $holder->first = new DropsSibling();
    $holder->first->holder = $holder;
    $holder->second = $target;
    return $holder;
}

function test($label, $target, $throw) {
    $holder = build($target);
    foreach (['unserialize' => serialize($holder), 'igbinary_unserialize' => igbinary_serialize($holder)] as $function => $data) {
        echo "-- $label: $function\n";
        DropsSibling::$throw = $throw;
        $GLOBALS['tracing'] = true;
        try {
            $result = $function($data);
            echo "second: ";
            var_dump($result->second);
        } catch (Exception $e) {
            echo "caught: ", $e->getMessage(), "\n";
        }
        unset($result);
        $GLOBALS['tracing'] = false;
    }
}

test('__wakeup', new WakeupTarget(), false);
test('__unserialize', new UnserializeTarget(), false);
// The objects with pending calls are marked as destructed when an earlier call fails.
test('__wakeup after exception', new WakeupTarget(), true);
test('__unserialize after exception', new UnserializeTarget(), true);
echo "Done\n";
?>
--EXPECT--
-- __wakeup: unserialize
DropsSibling::__wakeup
WakeupTarget::__wakeup value=intact
WakeupTarget::__destruct
second: NULL
-- __wakeup: igbinary_unserialize
DropsSibling::__wakeup
WakeupTarget::__wakeup value=intact
WakeupTarget::__destruct
second: NULL
-- __unserialize: unserialize
DropsSibling::__wakeup
UnserializeTarget::__unserialize value=intact
UnserializeTarget::__destruct
second: NULL
-- __unserialize: igbinary_unserialize
DropsSibling::__wakeup
UnserializeTarget::__unserialize value=intact
UnserializeTarget::__destruct
second: NULL
-- __wakeup after exception: unserialize
DropsSibling::__wakeup
caught: thrown by DropsSibling::__wakeup
-- __wakeup after exception: igbinary_unserialize
DropsSibling::__wakeup
caught: thrown by DropsSibling::__wakeup
-- __unserialize after exception: unserialize
DropsSibling::__wakeup
caught: thrown by DropsSibling::__wakeup
-- __unserialize after exception: igbinary_unserialize
DropsSibling::__wakeup
caught: thrown by DropsSibling::__wakeup
Done
