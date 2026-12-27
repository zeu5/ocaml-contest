(* Test 1: Non-atomic lost update bug (requires granularity=full to catch) *)
let () =
  let counter = ref 0 in
  let inc () =
    let v = !counter in
    counter := v + 1
  in
  let d1 = Domain.spawn inc in
  let d2 = Domain.spawn inc in
  Domain.join d1;
  Domain.join d2;
  if !counter <> 2 then begin
    Printf.eprintf "Assertion failed: counter = %d (expected 2)\n%!" !counter;
    exit 1
  end
