--TEST--
igbinary_unserialize nesting level treats empty arrays as scalars
--FILE--
<?php
// igbinary_serialize() always writes an empty array with an 8-bit element count,
// other encoders may use any of the three widths.
// array(1) { 0 => <inner array> }

$empty = [[], 1];
$data = igbinary_serialize($empty);
$r = igbinary_unserialize($data, ['max_depth' => 1]);
echo "empty array, max depth 1: ",  json_encode($r), "\n";
$r = igbinary_unserialize($data, ['max_depth' => 2]);
echo "empty array, max depth 2: ",  json_encode($r), "\n";

--EXPECTF--
empty array, max depth 1: [[],1]
empty array, max depth 2: [[],1]
