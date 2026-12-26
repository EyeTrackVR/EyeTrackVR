#include "trackers/core_ml_session.hpp"

#import <CoreML/CoreML.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace etvr {
namespace {

[[noreturn]] void fail(NSError* error) {
    throw std::runtime_error(error ? error.localizedDescription.UTF8String : "Core ML failed");
}

NSString* text(const std::string& utf8) { return @(utf8.c_str()); }

struct Port {
    NSString* name;
    NSArray<NSNumber*>* shape;
    NSArray<NSNumber*>* strides;  // of dense numbers

    explicit Port(const TensorInfo& info) : name(text(info.name)) {
        NSMutableArray<NSNumber*>*sizes = [NSMutableArray array], *steps = [NSMutableArray array];
        int64_t step = 1;
        for (size_t i = info.shape.size(); i-- > 0;) {
            [sizes insertObject:@(info.shape[i]) atIndex:0];
            [steps insertObject:@(step) atIndex:0];
            step *= info.shape[i];
        }
        shape = sizes;
        strides = steps;
    }
};

std::vector<Port> ports(const std::vector<TensorInfo>& infos, NSDictionary<NSString*, MLFeatureDescription*>* model) {
    std::vector<Port> made;
    if (model.count != infos.size()) throw std::runtime_error("The Core ML model has other inputs or outputs");
    for (const TensorInfo& info : infos) {
        const Port& port = made.emplace_back(info);
        MLMultiArrayConstraint* array = model[port.name].multiArrayConstraint;
        // Outputs come without a shape
        const bool sized = array.shape.count > 0;
        if (!array || array.dataType != MLMultiArrayDataTypeFloat32 || (sized && ![array.shape isEqualToArray:port.shape])) {
            throw std::runtime_error("The Core ML model has another " + info.name);
        }
    }
    return made;
}

// Core ML may leave gaps between the rows
void copy_dense(const float* from, MLMultiArray* array, float* to) {
    constexpr size_t kMostAxes = 8;
    size_t axes = array.shape.count;
    if (axes > kMostAxes) throw std::runtime_error("Core ML gave an array of too many axes");
    NSInteger sizes[kMostAxes], steps[kMostAxes], at[kMostAxes] = {};
    for (size_t i = 0; i < axes; ++i) {
        sizes[i] = array.shape[i].integerValue;
        steps[i] = array.strides[i].integerValue;
    }
    // What lies together is copied at once
    NSInteger together = 1;
    while (axes > 0 && steps[axes - 1] == together) together *= sizes[--axes];
    while (true) {
        std::memcpy(to, from, static_cast<size_t>(together) * sizeof(float));
        to += together;
        size_t axis = axes;
        while (axis > 0) {
            --axis;
            from += steps[axis];
            if (++at[axis] < sizes[axis]) break;
            from -= steps[axis] * sizes[axis];
            at[axis] = 0;
            if (axis == 0) return;
        }
        if (axes == 0) return;
    }
}

}  // namespace

struct CoreMlSession::Impl {
    MLModel* model;
    std::vector<Port> inputs, outputs;
    std::mutex running;  // an MLModel is for one thread at a time
};

CoreMlSession::CoreMlSession(const std::filesystem::path& compiled, const std::vector<TensorInfo>& inputs,
                             const std::vector<TensorInfo>& outputs)
    : impl_(std::make_unique<Impl>()) {
    @autoreleasepool {
        MLModelConfiguration* wanted = [[MLModelConfiguration alloc] init];
        wanted.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
        NSError* error = nil;
        NSURL* folder = [NSURL fileURLWithPath:text(compiled.string()) isDirectory:YES];
        impl_->model = [MLModel modelWithContentsOfURL:folder configuration:wanted error:&error];
        if (!impl_->model) fail(error);
        impl_->inputs = ports(inputs, impl_->model.modelDescription.inputDescriptionsByName);
        impl_->outputs = ports(outputs, impl_->model.modelDescription.outputDescriptionsByName);
    }
}
CoreMlSession::~CoreMlSession() = default;

void CoreMlSession::run(std::span<const float* const> inputs, std::span<float* const> outputs) const {
    @autoreleasepool {
        NSError* error = nil;
        NSMutableDictionary<NSString*, id>* given = [NSMutableDictionary dictionaryWithCapacity:inputs.size()];
        for (size_t i = 0; i < impl_->inputs.size(); ++i) {
            const Port& input = impl_->inputs[i];
            MLMultiArray* array = [[MLMultiArray alloc] initWithDataPointer:const_cast<float*>(inputs[i])
                                                                      shape:input.shape
                                                                   dataType:MLMultiArrayDataTypeFloat32
                                                                    strides:input.strides
                                                                deallocator:nil
                                                                      error:&error];
            if (!array) fail(error);
            given[input.name] = array;
        }
        MLDictionaryFeatureProvider* features = [[MLDictionaryFeatureProvider alloc] initWithDictionary:given error:&error];
        if (!features) fail(error);
        id<MLFeatureProvider> made;
        {
            std::lock_guard lock(impl_->running);
            made = [impl_->model predictionFromFeatures:features error:&error];
        }
        if (!made) fail(error);
        for (size_t i = 0; i < impl_->outputs.size(); ++i) {
            const Port& output = impl_->outputs[i];
            MLMultiArray* array = [made featureValueForName:output.name].multiArrayValue;
            if (!array || array.dataType != MLMultiArrayDataTypeFloat32 || ![array.shape isEqualToArray:output.shape]) {
                throw std::runtime_error("Core ML gave another " + std::string(output.name.UTF8String));
            }
            float* const to = outputs[i];
            [array getBytesWithHandler:^(const void* bytes, NSInteger) {
                copy_dense(static_cast<const float*>(bytes), array, to);
            }];
        }
    }
}

}  // namespace etvr
