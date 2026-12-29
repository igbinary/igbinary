--TEST--
Empty arrays have the same wire format regardless of storage and preserve nested reference IDs
--FILE--
<?php
$a = ['id' => 42];
unset($a['id']);
foreach ([[], $a] as $empty) {
    $packed = igbinary_serialize($empty);
    echo bin2hex($packed), "\n";
    var_dump(igbinary_unserialize($packed) === []);
}

$obj = new stdClass();
$nested = [[], $obj, &$a, &$a, $obj];
$result = igbinary_unserialize(igbinary_serialize($nested));
$result[2][] = 42;
var_dump($result[0] === [], $result[3] === [42], $result[1] === $result[4]);
?>
--EXPECT--
000000021400
bool(true)
000000021400
bool(true)
bool(true)
bool(true)
bool(true)
