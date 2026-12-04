# A finite body (to_ary) whose first chunk is :kb KB and whose each then
# raises: the one-chunk lookahead row. mod_rb commits a finite body only at
# the chunk after the first 64 KB, so the raise comes before the commit and
# the answer is a clean 500, whatever the first chunk's size.
# Served by a Rack endpoint (routes.rb) with its own ETag, because Rack::ETag
# would otherwise call to_ary itself and the error would become Rails' page.
class FiniteRaiseBody
  def initialize(kb)
    @kb = kb
  end

  def each
    yield "x" * (@kb * 1024)
    raise "heavy/finite_raise: raised after a #{@kb} KB first chunk"
  end

  # SPEC.rdoc:246: to_ary must give what each gives, so it raises too.
  def to_ary
    each { nil }
  end

  def self.call(env)
    kb = env["action_dispatch.request.path_parameters"][:kb].to_i.clamp(1, 1024)
    [200, { "content-type" => "application/octet-stream", "etag" => %(W/"finite-raise-#{kb}") }, new(kb)]
  end
end
