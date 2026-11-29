--TEST--
igbinary_unserialize() restores Serializable data of a class that does not exist as an incomplete object, like unserialize()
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

// The data names a class that does not exist when it is unserialized.
echo "-- unserialize\n";
show(unserialize(str_replace('Legacy', 'Absent', serialize($value))));
echo "-- igbinary_unserialize\n";
show(igbinary_unserialize(str_replace('Legacy', 'Absent', igbinary_serialize($value))));
?>
--EXPECTF--
-- unserialize

Warning: Class __PHP_Incomplete_Class has no unserializer in %s on line %d
array(4) {
  [0]=>
  string(6) "before"
  [1]=>
  object(__PHP_Incomplete_Class)#%d (1) {
    ["__PHP_Incomplete_Class_Name"]=>
    string(6) "Absent"
  }
  [2]=>
  string(5) "after"
  [3]=>
  object(__PHP_Incomplete_Class)#%d (1) {
    ["__PHP_Incomplete_Class_Name"]=>
    string(6) "Absent"
  }
}
bool(true)
-- igbinary_unserialize

Warning: Class __PHP_Incomplete_Class has no unserializer in %s on line %d
array(4) {
  [0]=>
  string(6) "before"
  [1]=>
  object(__PHP_Incomplete_Class)#%d (1) {
    ["__PHP_Incomplete_Class_Name"]=>
    string(6) "Absent"
  }
  [2]=>
  string(5) "after"
  [3]=>
  object(__PHP_Incomplete_Class)#%d (1) {
    ["__PHP_Incomplete_Class_Name"]=>
    string(6) "Absent"
  }
}
bool(true)
