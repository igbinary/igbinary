--TEST--
igbinary_unserialize() calls Serializable::unserialize() of a class listed in allowed_classes, like unserialize()
--INI--
; php 8.1 deprecates using Serializable without __serialize/__unserialize. Suppress deprecations.
error_reporting=E_ALL & ~E_DEPRECATED
--FILE--
<?php
class Legacy implements Serializable {
    public $value;

    public function serialize() {
        return 'payload';
    }

    public function unserialize($data) {
        echo "Legacy::unserialize\n";
        $this->value = $data;
    }
}

function show($result) {
    var_dump($result);
    // The second occurrence refers to the first one.
    var_dump(is_array($result) && $result[1] === $result[3]);
}

$legacy = new Legacy();
$value = ['before', $legacy, 'after', $legacy];
$options = ['allowed_classes' => ['Legacy']];

echo "-- unserialize\n";
show(unserialize(serialize($value), $options));
echo "-- igbinary_unserialize\n";
show(igbinary_unserialize(igbinary_serialize($value), $options));
?>
--EXPECTF--
-- unserialize
Legacy::unserialize
array(4) {
  [0]=>
  string(6) "before"
  [1]=>
  object(Legacy)#%d (1) {
    ["value"]=>
    string(7) "payload"
  }
  [2]=>
  string(5) "after"
  [3]=>
  object(Legacy)#%d (1) {
    ["value"]=>
    string(7) "payload"
  }
}
bool(true)
-- igbinary_unserialize
Legacy::unserialize
array(4) {
  [0]=>
  string(6) "before"
  [1]=>
  object(Legacy)#%d (1) {
    ["value"]=>
    string(7) "payload"
  }
  [2]=>
  string(5) "after"
  [3]=>
  object(Legacy)#%d (1) {
    ["value"]=>
    string(7) "payload"
  }
}
bool(true)
