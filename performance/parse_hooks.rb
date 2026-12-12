# frozen_string_literal: true

# Run each profile in a fresh process with the same setup as parse_cpu.rb.
# Count callbacks so an engine that bypasses a hook is visible in the results.
require_relative "parse_cpu"

label, version, profile, iterations = ARGV
meta = ParseCPU.load_engine(label, version)
require "json"

calls = 0
case profile
when "none"
  # Baseline.
when "tag"
  registry = defined?(Liquid::Environment) ? Liquid::Environment.default : Liquid::Template
  registry.register_tag("custom_tag", Class.new(Liquid::Tag))
when "strict_parse", "render", "expression", "compile_evaluate"
  owner = profile == "expression" ? Liquid::Parser : Liquid::Variable
  owner.instance_method(profile)
  wrapper = Module.new do
    if profile == "expression"
      define_method(:expression) do
        calls += 1
        super()
      end
    else
      define_method(profile) do |arg|
        calls += 1
        super(arg)
      end
    end
  end
  owner.prepend(wrapper)
else
  raise ArgumentError, profile
end

puts JSON.generate(meta: meta, profile: profile)
flat = ParseCPU.fixtures.find { |fixture| fixture.fetch("id") == "short_lookups/flat" }
fields = (1..9).to_h { |i| ["field#{i}", "v#{i}"] }
multiline = {
  "id" => "multiline",
  "source" => fields.keys.map { |key| "{{ item.#{key} | upcase }}" }.join("\n"),
  "assigns" => { "item" => fields },
  "expected" => fields.values.join("\n").upcase,
}
[flat, multiline].each do |fixture|
  prepared = ParseCPU.verify(fixture)
  source, assigns = fixture.values_at("source", "assigns")
  {
    parse: -> { Liquid::Template.parse(source, ParseCPU::OPTIONS) },
    render: -> { prepared.render!(assigns) },
    parse_render: -> { Liquid::Template.parse(source, ParseCPU::OPTIONS).render!(assigns) },
  }.each do |phase, operation|
    calls = 0
    operation.call
    observed = calls
    samples = ParseCPU.measure(operation, Integer(iterations || 500), 50)
    puts JSON.generate(
      engine: label,
      fixture: fixture.fetch("id"),
      profile: profile,
      phase: phase,
      calls: observed,
      samples: samples,
    )
  end
end
