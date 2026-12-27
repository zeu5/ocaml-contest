(* Concurrent counter WITHOUT locks (unsynchronized ref).
   Bug: non-atomic read-modify-write (!counter + 1) suffers from lost updates.
   Caught by ocamlmc with granularity=full (-g full). *)

let num_domains = 2
let increments_per_domain = 2

let () =
  let counter = ref 0 in
  let worker () =
    for _ = 1 to increments_per_domain do
      let v = !counter in
      counter := v + 1
    done
  in
  let domains = Array.init num_domains (fun _ -> Domain.spawn worker) in
  Array.iter Domain.join domains;
  let expected = num_domains * increments_per_domain in
  if !counter <> expected then begin
    Printf.eprintf "[counter_unlocked] BUG: counter = %d, expected %d\n%!"
      !counter expected;
    exit 1
  end
